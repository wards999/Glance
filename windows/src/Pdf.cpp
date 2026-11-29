#include "Pdf.h"

#include "Navigator.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <cstring>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <type_traits>

namespace Pdf {

namespace {

// The handful of PDFium functions Glance uses, looked up at run time so there's nothing to link
// against and the DLL only loads when it's needed.
using Document = void*;
using Page = void*;
using Bitmap = void*;
struct SizeF {
    float width;
    float height;
};

/// FPDF_FILEACCESS: PDFium asks for the bytes it needs. Reading through a Win32 handle works with
/// any file name (PDFium's own file opening can't do non-English paths on Windows) and reads only
/// the parts of the file it uses.
struct FileAccess {
    unsigned long length;
    int (*getBlock)(void* param, unsigned long position, unsigned char* buffer, unsigned long size);
    void* param;
};

int readBlock(void* param, unsigned long position, unsigned char* buffer, unsigned long size) {
    OVERLAPPED at{};
    at.Offset = position;
    DWORD read = 0;
    return ReadFile(static_cast<HANDLE>(param), buffer, size, &read, &at) && read == size ? 1 : 0;
}

struct Api {
    void (*initLibrary)();
    unsigned long (*lastError)();
    Document (*loadCustomDocument)(FileAccess* file, const char* password);
    void (*closeDocument)(Document);
    int (*pageCount)(Document);
    int (*pageSizeByIndex)(Document, int index, SizeF* size);
    Page (*loadPage)(Document, int index);
    void (*closePage)(Page);
    Bitmap (*createBitmap)(int width, int height, int format, void* firstScan, int stride);
    void (*destroyBitmap)(Bitmap);
    void (*renderPage)(Bitmap, Page, int x, int y, int width, int height, int rotate, int flags);
};

constexpr int kBitmapBGRA = 4;     // FPDFBitmap_BGRA: the byte order Glance's pixels already use
constexpr int kRenderAnnotations = 0x01;  // FPDF_ANNOT: draw form fields and stamps too
constexpr size_t kOpenDocuments = 4;
constexpr size_t kOpenPages = 6;   // open pages keep their decoded images: re-rendering is fast

struct OpenDocument {
    std::wstring path;
    Document document = nullptr;
    std::vector<SizeF> sizes;  // per page, in points, after the page's own rotation
    HANDLE file = INVALID_HANDLE_VALUE;
    std::unique_ptr<FileAccess> access;  // PDFium keeps a pointer to it, so it never moves
};

struct OpenPage {
    Document document;
    int index;
    Page page;
};

/// One copy of PDFium. PDFium isn't safe to call from several threads, so each copy is used by
/// one thread at a time. Glance loads them in pairs (pdfium.dll, and the same file under other
/// names, which Windows loads as separate copies): a pair draws the two pages of a spread at the
/// same time, and with two pairs a second spread is drawn alongside, so holding a key down
/// through a magazine keeps up.
///
/// Some pages take PDFium seconds (DeviceN-coloured photos: a colour formula per pixel). The page
/// you're waiting for shouldn't queue behind one being drawn ahead, so work is taken one page at
/// a time and decoding ahead waits while anything urgent is queued.
struct Engine {
    std::mutex lock;
    std::condition_variable turnFree;
    std::atomic<int> urgentWaiting{0};
    Api api{};
    bool loaded = false;
    bool loadFailed = false;
    std::list<OpenDocument> documents;  // most recent first
    std::list<OpenPage> pages;          // most recent first
};

constexpr int kEngines = 4;
Engine g_engines[kEngines];

/// Two copies, or four where there are processors to spare for them (each keeps its own copy
/// of the open PDF and its last few pages).
int enginesInUse() {
    static const int count = std::thread::hardware_concurrency() >= 8 ? 4 : 2;
    return count;
}

/// Holds an engine for one step of work.
class Turn {
public:
    Turn(Engine& engine, bool urgent) : engine_(engine), lock_(engine.lock) {
        if (urgent) return;
        engine_.turnFree.wait(lock_, [this] { return engine_.urgentWaiting == 0; });
    }
    ~Turn() {
        lock_.unlock();
        engine_.turnFree.notify_all();
    }

private:
    Engine& engine_;
    std::unique_lock<std::mutex> lock_;
};

/// Marks an urgent request as queued (on every engine) for as long as it exists.
class UrgentClaim {
public:
    // Counted straight away, without waiting for the lock, so work ahead can't slip in first.
    explicit UrgentClaim(bool urgent) : urgent_(urgent) {
        if (!urgent_) return;
        for (Engine& engine : g_engines) ++engine.urgentWaiting;
    }
    ~UrgentClaim() {
        if (!urgent_) return;
        for (Engine& engine : g_engines) {
            {
                // Under the lock, so work ahead that's about to wait can't miss the wake-up.
                std::lock_guard lock(engine.lock);
                --engine.urgentWaiting;
            }
            engine.turnFree.notify_all();
        }
    }

private:
    bool urgent_;
};

std::wstring dllPath() {
    wchar_t exe[MAX_PATH * 4];
    DWORD length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    return Navigator::folderOf(std::wstring(exe, length)) + L"\\pdfium.dll";
}

/// Another engine's DLL (`number` 2 and up): pdfium.dll copied under another name (Windows would
/// hand back the already-loaded copy for the same file), refreshed whenever pdfium.dll changes.
std::wstring copyDllPath(int number) {
    wchar_t folder[MAX_PATH * 4];
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", folder, static_cast<DWORD>(std::size(folder)));
    if (!length || length >= std::size(folder)) return {};
    std::wstring path = std::wstring(folder, length) + L"\\Glance";
    CreateDirectoryW(path.c_str(), nullptr);
    path += L"\\pdfium-" + std::to_wstring(number) + L".dll";
    WIN32_FILE_ATTRIBUTE_DATA source{}, copy{};
    if (!GetFileAttributesExW(dllPath().c_str(), GetFileExInfoStandard, &source)) return {};
    const bool current = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &copy) &&
                         copy.nFileSizeLow == source.nFileSizeLow && copy.nFileSizeHigh == source.nFileSizeHigh &&
                         CompareFileTime(&copy.ftLastWriteTime, &source.ftLastWriteTime) == 0;
    if (!current && !CopyFileW(dllPath().c_str(), path.c_str(), FALSE)) return {};
    return path;
}

/// Loads an engine's DLL on first use. Call with its lock held.
const Api* api(Engine& engine) {
    if (engine.loaded || engine.loadFailed) return engine.loaded ? &engine.api : nullptr;
    const double start = nowMs();
    const int number = static_cast<int>(&engine - g_engines) + 1;
    const bool first = number == 1;
    const std::wstring file = first ? dllPath() : copyDllPath(number);
    HMODULE module = file.empty() ? nullptr : LoadLibraryExW(file.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    Api& loaded = engine.api;
    bool ok = module != nullptr;
    auto find = [&](auto& function, const char* name) {
        if (!ok) return;
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(reinterpret_cast<void*>(GetProcAddress(module, name)));
        ok = function != nullptr;
    };
    find(loaded.initLibrary, "FPDF_InitLibrary");
    find(loaded.lastError, "FPDF_GetLastError");
    find(loaded.loadCustomDocument, "FPDF_LoadCustomDocument");
    find(loaded.closeDocument, "FPDF_CloseDocument");
    find(loaded.pageCount, "FPDF_GetPageCount");
    find(loaded.pageSizeByIndex, "FPDF_GetPageSizeByIndexF");
    find(loaded.loadPage, "FPDF_LoadPage");
    find(loaded.closePage, "FPDF_ClosePage");
    find(loaded.createBitmap, "FPDFBitmap_CreateEx");
    find(loaded.destroyBitmap, "FPDFBitmap_Destroy");
    find(loaded.renderPage, "FPDF_RenderPageBitmap");
    if (!ok) {
        engine.loadFailed = true;
        trace(first ? "pdfium.dll missing or unusable" : "a PDFium copy is unavailable: fewer pages at a time");
        return nullptr;
    }
    loaded.initLibrary();
    engine.loaded = true;
    char line[64];
    snprintf(line, sizeof(line), "PDFium copy %d loaded in %.0f ms", number, nowMs() - start);
    trace(line);
    return &engine.api;
}

/// The engine that draws `page` (1-based): left pages on one of a pair, right pages on the other,
/// and with four, alternate spreads on alternate pairs (pages 2-3 on one, 4-5 on the other...),
/// so each keeps its own pages open. A copy that can't load passes its pages to the first pair.
Engine& engineFor(int page) {
    auto usable = [](Engine& engine) {
        std::lock_guard lock(engine.lock);
        return api(engine) != nullptr;
    };
    const int pair = enginesInUse() >= 4 ? (page / 2) % 2 : 0;
    Engine& left = g_engines[pair * 2];
    Engine& right = g_engines[pair * 2 + 1];
    if (page % 2 == 0) return pair == 0 || usable(left) ? left : g_engines[0];
    if (usable(right)) return right;
    return pair == 0 || !usable(g_engines[1]) ? g_engines[0] : g_engines[1];
}

// Passwords live apart from the engines so the UI never waits behind a slow page to check them.
std::mutex g_passwordLock;
std::vector<std::pair<std::wstring, std::string>> g_passwords;  // path, UTF-8 password
std::vector<std::wstring> g_needsPassword;
constexpr unsigned long kPasswordError = 4;  // FPDF_ERR_PASSWORD

std::string passwordFor(const std::wstring& path) {
    std::lock_guard lock(g_passwordLock);
    for (const auto& [file, password] : g_passwords) {
        if (samePath(file, path)) return password;
    }
    return {};
}

void markNeedsPassword(const std::wstring& path, bool needs) {
    std::lock_guard lock(g_passwordLock);
    g_needsPassword.erase(std::remove_if(g_needsPassword.begin(), g_needsPassword.end(),
                                         [&](const std::wstring& file) { return samePath(file, path); }),
                          g_needsPassword.end());
    if (needs) g_needsPassword.push_back(path);
}

void closeDocument(Engine& engine, OpenDocument& opened) {
    for (auto it = engine.pages.begin(); it != engine.pages.end();) {
        if (it->document == opened.document) {
            engine.api.closePage(it->page);
            it = engine.pages.erase(it);
        } else {
            ++it;
        }
    }
    engine.api.closeDocument(opened.document);
    CloseHandle(opened.file);
}

/// Keeps the last few PDFs open while you turn their pages. Call with the engine's lock held.
OpenDocument* open(Engine& engine, const std::wstring& path) {
    for (auto it = engine.documents.begin(); it != engine.documents.end(); ++it) {
        if (samePath(it->path, path)) {
            engine.documents.splice(engine.documents.begin(), engine.documents, it);
            return &engine.documents.front();
        }
    }
    const Api* pdfium = api(engine);
    if (!pdfium) return nullptr;
    const double start = nowMs();
    OpenDocument opened;
    opened.path = path;
    opened.file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_RANDOM_ACCESS, nullptr);
    LARGE_INTEGER size{};
    if (opened.file == INVALID_HANDLE_VALUE || !GetFileSizeEx(opened.file, &size) || size.QuadPart > 0xFFFFFFFFLL) {
        if (opened.file != INVALID_HANDLE_VALUE) CloseHandle(opened.file);
        trace("PDF couldn't be opened");
        return nullptr;
    }
    opened.access = std::make_unique<FileAccess>(FileAccess{static_cast<unsigned long>(size.QuadPart), readBlock, opened.file});
    const std::string password = passwordFor(path);
    opened.document = pdfium->loadCustomDocument(opened.access.get(), password.empty() ? nullptr : password.c_str());
    if (!opened.document) {
        const bool locked = pdfium->lastError() == kPasswordError;
        markNeedsPassword(path, locked);
        CloseHandle(opened.file);
        trace(locked ? "PDF needs a password" : "PDF load failed (damaged?)");
        return nullptr;
    }
    markNeedsPassword(path, false);
    const int count = pdfium->pageCount(opened.document);
    for (int i = 0; i < count; ++i) {
        SizeF pageSize{612, 792};
        pdfium->pageSizeByIndex(opened.document, i, &pageSize);
        opened.sizes.push_back(pageSize);
    }
    engine.documents.push_front(std::move(opened));
    if (engine.documents.size() > kOpenDocuments) {
        closeDocument(engine, engine.documents.back());
        engine.documents.pop_back();
    }
    char line[80];
    snprintf(line, sizeof(line), "PDF loaded: %d pages in %.0f ms", count, nowMs() - start);
    trace(line);
    return &engine.documents.front();
}

/// An open page, kept so a second render (zoom, hold to zoom) doesn't decode its images again.
Page pageOf(Engine& engine, Document document, int index) {
    for (auto it = engine.pages.begin(); it != engine.pages.end(); ++it) {
        if (it->document == document && it->index == index) {
            engine.pages.splice(engine.pages.begin(), engine.pages, it);
            return it->page;
        }
    }
    Page page = engine.api.loadPage(document, index);
    if (!page) return nullptr;
    engine.pages.push_front(OpenPage{document, index, page});
    if (engine.pages.size() > kOpenPages) {
        engine.api.closePage(engine.pages.back().page);
        engine.pages.pop_back();
    }
    return page;
}

bool landscape(const SizeF& size) { return size.width > size.height; }

std::vector<std::vector<int>> group(const std::vector<SizeF>& sizes, int layout) {
    const int count = static_cast<int>(sizes.size());
    std::vector<std::vector<int>> screens;
    if (count == 0) return screens;
    int mode = layout / 2;
    if (mode == 0) {
        // Magazine-like (four or more mostly portrait pages): a cover, then spreads.
        const int sample = std::min(count, 20);
        int portrait = 0;
        for (int i = 0; i < sample; ++i) portrait += landscape(sizes[i]) ? 0 : 1;
        mode = count >= 4 && portrait * 5 >= sample * 4 ? 3 : 1;
    }
    if (mode == 1) {
        for (int page = 1; page <= count; ++page) screens.push_back({page});
        return screens;
    }
    int page = 1;
    if (mode == 3) {
        screens.push_back({1});
        page = 2;
    }
    while (page <= count) {
        // A landscape page is usually a spread already, so it stands alone.
        if (page == count || landscape(sizes[page - 1]) || landscape(sizes[page])) {
            screens.push_back({page});
            page += 1;
        } else {
            screens.push_back({page, page + 1});
            page += 2;
        }
    }
    return screens;
}

}  // namespace

int packLayout(int mode, bool rightToLeft) { return mode * 2 + (rightToLeft ? 1 : 0); }

bool isPdf(const std::wstring& path) { return Navigator::extensionOf(path) == L"pdf"; }

bool available() {
    static const bool present = GetFileAttributesW(dllPath().c_str()) != INVALID_FILE_ATTRIBUTES;
    return present;
}

bool needsPassword(const std::wstring& path) {
    std::lock_guard lock(g_passwordLock);
    for (const auto& file : g_needsPassword) {
        if (samePath(file, path)) return true;
    }
    return false;
}

void setPassword(const std::wstring& path, const std::wstring& password) {
    // PDFium takes the password as UTF-8.
    const int length = WideCharToMultiByte(CP_UTF8, 0, password.c_str(), static_cast<int>(password.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, password.c_str(), static_cast<int>(password.size()), utf8.data(), length, nullptr, nullptr);
    std::lock_guard lock(g_passwordLock);
    g_passwords.erase(std::remove_if(g_passwords.begin(), g_passwords.end(),
                                     [&](const auto& entry) { return samePath(entry.first, path); }),
                      g_passwords.end());
    g_passwords.emplace_back(path, std::move(utf8));
}

std::vector<std::vector<int>> spreads(const std::wstring& path, int layout) {
    UrgentClaim claim(true);
    Turn turn(g_engines[0], true);
    OpenDocument* opened = open(g_engines[0], path);
    return opened ? group(opened->sizes, layout) : std::vector<std::vector<int>>{};
}

std::shared_ptr<Decoded> decode(const std::wstring& path, UINT index, const DecodeRequest& request, int layout, bool urgent) {
    UrgentClaim claim(urgent);
    std::vector<SizeF> sizes;
    {
        Turn turn(g_engines[0], urgent);
        OpenDocument* opened = open(g_engines[0], path);
        if (!opened) return nullptr;
        sizes = opened->sizes;
    }
    const auto screens = group(sizes, layout);
    if (index >= screens.size()) return nullptr;
    const std::vector<int>& pages = screens[index];

    // Pages side by side, all scaled to the tallest page's height.
    float height = 0;
    for (int page : pages) height = std::max(height, sizes[page - 1].height);
    float width = 0;
    for (int page : pages) width += sizes[page - 1].width * height / std::max(sizes[page - 1].height, 1.0f);
    if (width <= 0 || height <= 0) return nullptr;

    // Vector pages have no native pixel size: "full resolution" is 4 pixels per point (288 dpi),
    // capped so a poster stays a sane size.
    const double fullScale = std::min(4.0, 16384.0 / std::max(width, height));
    const UINT fullW = static_cast<UINT>(std::lround(width * fullScale));
    const UINT fullH = static_cast<UINT>(std::lround(height * fullScale));
    const UINT full = std::max(fullW, fullH);
    UINT needed = full;
    if (request.boxWidth && request.boxHeight) {
        const double fit = std::min(double(request.boxWidth) / fullW, double(request.boxHeight) / fullH);
        needed = static_cast<UINT>(std::ceil(full * std::min(fit, 1.0)));
    } else if (request.longSide) {
        needed = std::min(request.longSide, full);
    }
    // Unlike JPEG, rendering costs the same per pixel at any size, so render exactly what's needed.
    const double scale = double(needed) / std::max(width, height);

    std::vector<int> drawOrder = pages;
    if (layout & 1) std::reverse(drawOrder.begin(), drawOrder.end());  // right to left
    std::vector<UINT> pageWidths;
    UINT outW = 0;
    const UINT outH = std::max(1u, static_cast<UINT>(std::lround(height * scale)));
    for (int page : drawOrder) {
        const float w = sizes[page - 1].width * height / std::max(sizes[page - 1].height, 1.0f);
        pageWidths.push_back(std::max(1u, static_cast<UINT>(std::lround(w * scale))));
        outW += pageWidths.back();
    }

    auto result = std::make_shared<Decoded>();
    result->frame = index;
    result->width = outW;
    result->height = outH;
    result->stride = outW * 4;
    result->pixels.reset(new (std::nothrow) uint8_t[result->bytes()]);
    if (!result->pixels) return nullptr;
    std::memset(result->pixels.get(), 0xFF, result->bytes());  // white, opaque paper

    // Each page on its engine; the two pages of a spread at the same time when they're on
    // different engines. One turn per page, so urgent work can get in between pages.
    auto renderOne = [&](size_t i, UINT left) {
        Engine& engine = engineFor(drawOrder[i]);
        Turn turn(engine, urgent);
        // The document may have been closed (evicted) while we waited; reopen if so.
        OpenDocument* opened = open(engine, path);
        Page page = opened ? pageOf(engine, opened->document, drawOrder[i] - 1) : nullptr;
        // Drawn straight into Glance's own pixels: no copy, no encode and decode in between.
        Bitmap bitmap = page ? engine.api.createBitmap(static_cast<int>(pageWidths[i]), static_cast<int>(outH), kBitmapBGRA,
                                                       result->pixels.get() + size_t(left) * 4, static_cast<int>(result->stride))
                             : nullptr;
        if (!bitmap) {
            char line[64];
            snprintf(line, sizeof(line), "PDF page %d FAILED to render", drawOrder[i]);
            trace(line);
            return false;
        }
        const double pageStart = nowMs();
        engine.api.renderPage(bitmap, page, 0, 0, static_cast<int>(pageWidths[i]), static_cast<int>(outH), 0, kRenderAnnotations);
        engine.api.destroyBitmap(bitmap);
        if (nowMs() - pageStart > 300) {
            char line[96];
            snprintf(line, sizeof(line), "PDF page %d is slow: %.0f ms (%s)", drawOrder[i], nowMs() - pageStart,
                     urgent ? "waited for" : "ahead");
            trace(line);
        }
        return true;
    };
    const double start = nowMs();
    bool ok = true;
    if (drawOrder.size() == 2 && &engineFor(drawOrder[0]) != &engineFor(drawOrder[1])) {
        bool secondOk = false;
        std::thread second([&] { secondOk = renderOne(1, pageWidths[0]); });
        ok = renderOne(0, 0);
        second.join();
        ok = ok && secondOk;
    } else {
        UINT left = 0;
        for (size_t i = 0; i < drawOrder.size() && ok; ++i) {
            ok = renderOne(i, left);
            left += pageWidths[i];
        }
    }
    if (!ok) return nullptr;
    char line[96];
    snprintf(line, sizeof(line), "PDF pages %d-%d rendered at %ux%u in %.0f ms", pages.front(), pages.back(), outW, outH,
             nowMs() - start);
    trace(line);

    ImageInfo& info = result->info;
    info.path = path;
    info.width = fullW;
    info.height = fullH;
    info.frameCount = static_cast<UINT>(screens.size());
    info.format = L"PDF document";
    info.isPdf = true;
    info.pdfFirstPage = pages.front();
    const std::wstring total = std::to_wstring(sizes.size());
    info.pdfPages = pages.size() == 1 ? L"Page " + std::to_wstring(pages[0]) + L" of " + total
                                      : L"Pages " + std::to_wstring(pages.front()) + L"–" + std::to_wstring(pages.back()) + L" of " + total;
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
        info.fileSize = (ULONGLONG(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
    }
    return result;
}

}  // namespace Pdf
