#include "Viewer.h"

#include "AdjustmentsDialog.h"
#include "Editing.h"
#include "FileTypes.h"
#include "ParameterStore.h"
#include "PasswordDialog.h"
#include "Pdf.h"
#include "SettingsDialog.h"
#include "Version.h"

#include <commdlg.h>
#include <d2d1effects.h>
#if __has_include(<d2d1effects_2.h>)
#include <d2d1effects_2.h>
#define GLANCE_HAS_SHARPEN 1
#endif
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <thread>
#include <unordered_set>

namespace {

bool pointInRect(const D2D1_RECT_F& rect, POINT p) {
    return p.x >= rect.left && p.x < rect.right && p.y >= rect.top && p.y < rect.bottom;
}

constexpr UINT WM_APP_DECODED = WM_APP + 1;
constexpr UINT WM_APP_FOLDER = WM_APP + 2;
constexpr UINT WM_APP_GPU_READY = WM_APP + 3;
constexpr UINT WM_APP_ANIMATION = WM_APP + 4;
constexpr UINT WM_APP_VIDEO = WM_APP + 5;
constexpr UINT WM_APP_VIDEO_PREVIEW = WM_APP + 6;
constexpr UINT_PTR kVideoPlayTimer = 6;  // a video starts once you've stopped on it
constexpr UINT_PTR kVideoTickTimer = 7;  // the controls' clock
constexpr UINT kVideoPlayDelayMs = 300;
constexpr UINT_PTR kNoticeTimer = 8;  // the note at the top goes after a few seconds
constexpr UINT kNoticeMs = 3000;
constexpr UINT_PTR kAnimationTimer = 4;
constexpr UINT_PTR kIdleTimer = 5;
constexpr UINT kIdleDelayMs = 1000;
constexpr size_t kAnimationBudget = size_t(512) << 20;  // longer/larger GIFs just show their first frame
constexpr UINT_PTR kSlideshowTimer = 1;
constexpr UINT_PTR kHoldTimer = 2;
constexpr UINT_PTR kBusyTimer = 3;
constexpr UINT kHoldDelayMs = 200;
constexpr UINT kBusyDelayMs = 150;
// Some PDF pages take PDFium over a second (DeviceN-coloured photos), so read a long way ahead:
// by the time you reach a heavy page it's usually done. A screen at window size is ~10 MB.
constexpr int kPdfPrefetch = 24;
constexpr wchar_t kClassName[] = L"GlanceViewer";
constexpr size_t kGpuBudget = size_t(1) << 30;  // 1 GB of decoded-ahead textures
constexpr int kSlideshowChoices[] = {1, 2, 3, 5, 10, 30};
constexpr UINT kEditedMarker = 0xFFFFFFFF;  // DecodeRequest::longSide of a cropped picture's cache key

enum Command {
    CmdOpen = 1,
    CmdSaveAs,
    CmdReload,
    CmdReveal,
    CmdWallpaper,
    CmdCopy,
    CmdCopyPath,
    CmdInfo,
    CmdFilename,
    CmdNext,
    CmdPrevious,
    CmdFirst,
    CmdLast,
    CmdLoop,
    CmdDescending,
    CmdSlideshow,
    CmdRotateRight,
    CmdRotateLeft,
    CmdCrop,
    CmdRevert,
    CmdAutoCorrect,
    CmdAdjustments,
    CmdKeepAdjustments,
    CmdZoomIn,
    CmdZoomOut,
    CmdFit,
    CmdActual,
    CmdEnlarge,
    CmdFullScreen,
    CmdRightToLeft,
    CmdRecycle,
    CmdPrint,
    CmdPaste,
    CmdCopyOriginal,
    CmdDateNow,
    CmdDateTaken,
    CmdNextPage,
    CmdPreviousPage,
    CmdSaveParameters,
    CmdClearParameters,
    CmdControls,
    CmdPdfThumbnails,
    CmdFileTypes,
    CmdPlayPause,
    CmdMute,
    CmdNextFile,
    CmdPreviousFile,
    CmdSettings,
    CmdAbout,
    CmdExit,
    CmdSortBase = 100,      // + SortOrder
    CmdIntervalBase = 200,  // + index into kSlideshowChoices
    CmdLosslessBase = 300,  // + 0 right, 1 left, 2 180°, 3 flip horizontal, 4 flip vertical
    CmdPdfLayoutBase = 400, // + Settings::pdfLayout
};

struct FolderResult {
    std::wstring selected;  // empty: a folder was opened, show its first image
    std::vector<FileEntry> files;
};

struct AnimationResult {
    unsigned generation;
    std::wstring path;
    std::shared_ptr<Animation> animation;
};

D2D1_MATRIX_3X2_F matrix(float m11, float m12, float m21, float m22, float dx = 0, float dy = 0) {
    D2D1_MATRIX_3X2_F m;
    m._11 = m11;
    m._12 = m12;
    m._21 = m21;
    m._22 = m22;
    m._31 = dx;
    m._32 = dy;
    return m;
}

D2D1_MATRIX_3X2_F identity() { return matrix(1, 0, 0, 1); }

D2D1_COLOR_F colour(COLORREF c, float alpha = 1) {
    return D2D1_COLOR_F{GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, alpha};
}

/// Everything WIC can decode, plus PDF and videos when asked for and available. Asks WIC once;
/// the caller's thread must have COM initialised.
std::unordered_set<std::wstring> supportedExtensions(bool withPictures, bool withPdf, bool withVideo) {
    std::unordered_set<std::wstring> extensions;
    if (withPictures) {
        for (const std::wstring& extension : Decoder::supportedExtensions()) {
            if (extension != L"pdf") extensions.insert(extension);
        }
    }
    if (withPdf && Pdf::available()) extensions.insert(L"pdf");
    if (withVideo && Video::available()) extensions.insert(Video::extensions().begin(), Video::extensions().end());
    return extensions;
}

/// Glance's file types, with their icons, for every extension this copy can open (FileTypes.h).
bool registerFileTypes() {
    std::vector<std::wstring> pictures, videos;
    for (const std::wstring& extension : Decoder::supportedExtensions()) {
        if (extension != L"pdf") pictures.push_back(extension);
    }
    if (Video::available()) videos = Video::extensions();
    return FileTypes::registerAll(pictures, Pdf::available(), videos);
}

std::wstring fileName(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

ComPtr<ID3D11Device> createDevice() {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
    ComPtr<ID3D11Device> device;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, device.put(), nullptr, nullptr);
    if (FAILED(hr)) {
        // No usable GPU (remote desktop, broken driver): software rendering still works.
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                          ARRAYSIZE(levels), D3D11_SDK_VERSION, device.put(), nullptr, nullptr);
    }
    trace("GPU device created");
    return device;
}


// MARK: - PDF thumbnails in Explorer (GlanceThumbnails.dll, beside Glance.exe)

constexpr wchar_t kThumbnailHandlerKey[] = L"Software\\Classes\\.pdf\\ShellEx\\{e357fccd-a995-4576-b01f-234630154e96}";
constexpr wchar_t kThumbnailServerKey[] =
    L"Software\\Classes\\CLSID\\{B6E3C3A1-5F0D-4E8B-9C2A-7D41E6F0A9B3}\\InprocServer32";
constexpr wchar_t kThumbnailClsid[] = L"{B6E3C3A1-5F0D-4E8B-9C2A-7D41E6F0A9B3}";

std::wstring thumbnailDll() {
    wchar_t exe[MAX_PATH * 4];
    const DWORD length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    return Navigator::folderOf(std::wstring(exe, length)) + L"\\GlanceThumbnails.dll";
}

bool thumbnailDllPresent() {
    return GetFileAttributesW(thumbnailDll().c_str()) != INVALID_FILE_ATTRIBUTES;
}

/// Registered for all users (the only kind Explorer uses), from this copy of Glance.
bool thumbnailsRegistered() {
    wchar_t value[MAX_PATH * 4] = L"";
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kThumbnailHandlerKey, nullptr, RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS ||
        _wcsicmp(value, kThumbnailClsid) != 0) {
        return false;
    }
    size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kThumbnailServerKey, nullptr, RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS) {
        return false;
    }
    return _wcsicmp(value, thumbnailDll().c_str()) == 0;
}

/// Runs regsvr32 as administrator (Windows asks first). False if it failed or was cancelled.
bool runRegsvr32(HWND owner, bool unregister) {
    const std::wstring arguments = std::wstring(unregister ? L"/u " : L"") + L"/s \"" + thumbnailDll() + L"\"";
    SHELLEXECUTEINFOW run{sizeof(run)};
    run.fMask = SEE_MASK_NOCLOSEPROCESS;
    run.hwnd = owner;
    run.lpVerb = L"runas";
    run.lpFile = L"regsvr32.exe";
    run.lpParameters = arguments.c_str();
    run.nShow = SW_HIDE;
    if (!ShellExecuteExW(&run) || !run.hProcess) return false;
    WaitForSingleObject(run.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(run.hProcess, &code);
    CloseHandle(run.hProcess);
    if (code != 0) SetLastError(ERROR_GEN_FAILURE);  // ran, but refused
    return code == 0;
}

}  // namespace

Viewer::Viewer(HINSTANCE instance) : instance_(instance), settings_(Settings::load()) {
    appliedSort_ = settings_.sortOrder;
    appliedDescending_ = settings_.descending;
    appliedPdfLayout_ = pdfLayout();
    appliedIncludePictures_ = settings_.includePictures;
    appliedIncludeVideos_ = settings_.includeVideos;
    appliedIncludePdfs_ = settings_.includePdfs;
    navigator_.wraps = settings_.loop;
}

Viewer::~Viewer() {
    pipeline_.reset();
}

// MARK: - Window

bool Viewer::create() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = windowProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // glance.ico (resource 1): large for Alt+Tab, small for the title bar and taskbar.
    wc.hIcon = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                             GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    // Black from the very first frame, before anything is drawn.
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int width = (work.right - work.left) * 8 / 10;
    int height = (work.bottom - work.top) * 8 / 10;
    int x = work.left + (work.right - work.left - width) / 2;
    int y = work.top + (work.bottom - work.top - height) / 2;
    // Clipping children keeps painting off the video's window when there is one.
    hwnd_ = CreateWindowExW(WS_EX_ACCEPTFILES, kClassName, L"Glance", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, width, height,
                            nullptr, nullptr, instance_, this);
    if (!hwnd_) return false;

    // Where the window was last time, if that's still on a screen.
    RECT saved = settings_.windowRect;
    if (saved.right - saved.left >= 320 && saved.bottom - saved.top >= 240 &&
        MonitorFromRect(&saved, MONITOR_DEFAULTTONULL)) {
        WINDOWPLACEMENT placement{sizeof(placement)};
        GetWindowPlacement(hwnd_, &placement);
        placement.rcNormalPosition = saved;
        placement.showCmd = SW_HIDE;
        SetWindowPlacement(hwnd_, &placement);
    }

    // Loading the GPU driver is the slowest part of starting up, so it runs on its own thread
    // and the window hears when it's done; nothing waits for it.
    pendingDevice_ = std::async(std::launch::async, [hwnd = hwnd_] {
        auto device = createDevice();
        PostMessageW(hwnd, WM_APP_GPU_READY, 0, 0);
        return device;
    });

    unsigned threads = std::clamp(std::thread::hardware_concurrency() / 4, 2u, 4u);
    pipeline_ = std::make_unique<Pipeline>(hwnd_, WM_APP_DECODED, cacheLimit(), threads);
    trace("window and decoder threads created");
    // Glance's file types are registered only when you ask (CmdFileTypes), not at launch: a new
    // unsigned program quietly rewriting a few hundred "open with" entries is what Windows
    // Defender's behaviour monitoring treats as a threat.
    return true;
}

size_t Viewer::cacheLimit() const {
    if (settings_.cacheMB > 0) return size_t(settings_.cacheMB) << 20;
    MEMORYSTATUSEX memory{sizeof(memory)};
    GlobalMemoryStatusEx(&memory);
    return static_cast<size_t>(std::min<ULONGLONG>(memory.ullTotalPhys / 4, ULONGLONG(4) << 30));
}

void Viewer::show(int showCommand) {
    if (settings_.startFullScreen()) {
        setFullScreen(true);
    } else {
        ShowWindow(hwnd_, settings_.maximized ? SW_MAXIMIZE : showCommand);
    }
    UpdateWindow(hwnd_);
    trace("window shown");
}

void Viewer::paintWithGdi(HDC dc) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    HBRUSH background = CreateSolidBrush(settings_.background);
    FillRect(dc, &client, background);
    DeleteObject(background);
    // GDI can't rotate cheaply; a rotated photo simply waits the extra moment for the GPU.
    if (!current_ || current_->info.orientation != 1 || quarterTurns_ != 0) return;

    double width, height;
    viewSize(width, height);
    const double left = width / 2 - centerX_ * zoom_;
    const double top = height / 2 - centerY_ * zoom_;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(current_->width);
    info.bmiHeader.biHeight = -static_cast<LONG>(current_->height);  // top-down rows
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, static_cast<int>(std::lround(left)), static_cast<int>(std::lround(top)),
                  static_cast<int>(std::lround(orientedWidth() * zoom_)), static_cast<int>(std::lround(orientedHeight() * zoom_)),
                  0, 0, static_cast<int>(current_->width), static_cast<int>(current_->height), current_->pixels.get(), &info,
                  DIB_RGB_COLORS, SRCCOPY);
    trace("first image painted with GDI");
}

LRESULT CALLBACK Viewer::windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        reinterpret_cast<Viewer*>(create->lpCreateParams)->hwnd_ = hwnd;
    }
    auto* viewer = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return viewer ? viewer->handle(message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT Viewer::handle(UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_APP_DECODED:
        onDecoded(std::unique_ptr<DecodeResult>(reinterpret_cast<DecodeResult*>(lParam)));
        return 0;

    case WM_APP_FOLDER: {
        std::unique_ptr<FolderResult> result(reinterpret_cast<FolderResult*>(lParam));
        if (result->selected.empty()) {
            navigator_.setFiles(std::move(result->files), L"");
            frame_ = 0;
            showCurrent();
        } else if (const std::wstring* now = navigator_.current(); now && samePath(*now, result->selected)) {
            // Only if you haven't opened something else meanwhile.
            navigator_.setFiles(std::move(result->files), result->selected);
            updateTitle();
            prefetchNeighbors();
            render();
        }
        return 0;
    }

    case WM_APP_ANIMATION: {
        std::unique_ptr<AnimationResult> result(reinterpret_cast<AnimationResult*>(lParam));
        if (result->generation != animationGeneration_ || !result->animation || result->animation->frames.size() < 2 || !current_ ||
            !samePath(result->path, current_->info.path)) {
            return 0;  // you've moved on
        }
        animation_ = result->animation;
        animationFrame_ = 0;
        showAnimationFrame();
        return 0;
    }

    case WM_APP_VIDEO:
        if (video_ && video_->handleEvents()) {
            updateTitle();
            syncVideoControls();  // the size and length, for the info
        }
        return 0;

    case WM_APP_VIDEO_PREVIEW:
        if (video_) video_->takePreview(lParam);
        return 0;

    case WM_APP_GPU_READY:
        // Swap to GPU drawing; the picture doesn't move, only the drawing path changes.
        if (!context_ && initGraphics()) {
            if (current_) shown_ = gpuFor(currentKey_, current_);
            if (animation_) {
                showAnimationFrame();  // a GIF's frames can be ready before the GPU is
            } else {
                render();
            }
        }
        return 0;

    case WM_TIMER:
        if (wParam == VideoPlayer::kScrubTimer) {
            if (video_) video_->scrubRested();
            else KillTimer(hwnd_, wParam);
            return 0;
        }
        if (wParam == kVideoPlayTimer) {
            KillTimer(hwnd_, kVideoPlayTimer);
            if (showingVideo_ && video_ && settings_.videoAutoplay) video_->play();
            syncVideoControls();
            return 0;
        }
        if (wParam == kNoticeTimer) {
            KillTimer(hwnd_, kNoticeTimer);
            notice_.clear();
            render();
            return 0;
        }
        if (wParam == kVideoTickTimer) {
            if (showingVideo_ && video_) video_->tick();
            return 0;
        }
        if (wParam == kSlideshowTimer) {
            if (showingVideo_ && video_ && video_->playing()) return 0;  // a video plays to its end first
            direction_ = 1;
            if (showingPdf() && frame_ + 1 < pdfScreens_) {
                ++frame_;
                showCurrent();
            } else if (navigator_.move(1)) {
                frame_ = 0;
                showCurrent();
            } else {
                setSlideshow(false);
            }
        } else if (wParam == kHoldTimer) {
            KillTimer(hwnd_, kHoldTimer);
            holdPending_ = false;
            if (dragging_ && !didDrag_) beginMagnify();
        } else if (wParam == kBusyTimer) {
            KillTimer(hwnd_, kBusyTimer);
            if (waiting_) {
                busy_ = true;
                render();
            }
        } else if (wParam == kAnimationTimer) {
            if (animation_) {
                animationFrame_ = (animationFrame_ + 1) % animation_->frames.size();
                showAnimationFrame();
            }
        } else if (wParam == kIdleTimer) {
            // The mouse has rested: hide the buttons (unless it's on them) and, in full
            // screen, the pointer.
            KillTimer(hwnd_, kIdleTimer);
            if (showingVideo_) {
                if (barVisible_ && !(video_ && video_->overControls(lastMouse_))) barVisible_ = false;
                syncVideoControls();
            } else if (barVisible_ && controlBarHit(lastMouse_) < 0) {
                barVisible_ = false;
                barHover_ = -1;
                render();
            }
            // Only while the pointer is over the picture (full screen or in a window, not the title
            // bar): hiding it over another app (after a quick move to another monitor, say) could
            // leave it invisible there.
            POINT pointer{};
            GetCursorPos(&pointer);
            POINT inside = pointer;
            ScreenToClient(hwnd_, &inside);
            RECT client{};
            GetClientRect(hwnd_, &client);
            if (settings_.hideCursor && !dragging_ && WindowFromPoint(pointer) == hwnd_ && PtInRect(&client, inside) &&
                !(showingVideo_ && video_ && video_->overControls(lastMouse_))) {
                cursorHidden_ = true;
                hiddenAt_ = pointer;
                SetCursor(nullptr);
            }
        }
        return 0;

    case WM_SETCURSOR:
        if (endButtonHover_ && endPage_ && LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        if (cursorHidden_) {
            // Any movement at all brings it back, even one whose WM_MOUSEMOVE went elsewhere.
            POINT pointer{};
            GetCursorPos(&pointer);
            if (LOWORD(lParam) == HTCLIENT && pointer.x == hiddenAt_.x && pointer.y == hiddenAt_.y) {
                SetCursor(nullptr);
                return TRUE;
            }
            cursorHidden_ = false;
        }
        break;

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        KillTimer(hwnd_, kIdleTimer);
        cursorHidden_ = false;
        if (barVisible_ || cornerInfo_) {
            barVisible_ = false;
            barHover_ = -1;
            cornerInfo_ = false;
            render();
        }
        if (video_) video_->mouseLeave();
        syncVideoControls();
        return 0;

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            if (video_) {
                video_->setFullScreen(fullScreen_);
                video_->layout();
            }
            resize();
            if (zoomMode_ != ZoomMode::Custom) applyZoomMode(); else clampCenter();
            render();
            requestResolutionIfNeeded();
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(hwnd_, &paint);
        if (!context_) paintWithGdi(dc);
        EndPaint(hwnd_, &paint);
        render();
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;  // everything is painted in WM_PAINT; avoid a flash of the class brush

    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        info->ptMinTrackSize = {320, 240};
        return 0;
    }

    case WM_DPICHANGED: {
        auto* suggested = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_KEYDOWN: {
        // Bit 30: the key was already down, so this is Windows repeating a held key.
        keyRepeating_ = (lParam & (1 << 30)) != 0;
        const bool handled = onKey(wParam, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0);
        keyRepeating_ = false;
        if (handled) return 0;
        break;
    }

    case WM_SYSKEYDOWN:
        if (wParam == VK_RETURN) {  // Alt+Enter
            setFullScreen(!fullScreen_);
            return 0;
        }
        break;

    case WM_MOUSEWHEEL: {
        POINT p{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd_, &p);
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        bool control = GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL;
        if (showingVideo_ && video_ && (control || !settings_.wheelNavigates)) {
            video_->changeVolume(delta > 0 ? 5 : -5);  // where pictures would zoom, videos get louder
            return 0;
        }
        if (settings_.wheelNavigates && !control) {
            // High-resolution wheels send small steps; act on whole notches.
            wheelRemainder_ += delta;
            while (std::abs(wheelRemainder_) >= WHEEL_DELTA) {
                go(wheelRemainder_ > 0 ? -1 : 1);
                wheelRemainder_ -= wheelRemainder_ > 0 ? WHEEL_DELTA : -WHEEL_DELTA;
            }
        } else if (current_ && !endPage_) {
            setZoom(zoom_ * std::pow(1.2, double(delta) / WHEEL_DELTA), p.x, p.y);
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        const POINT p{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (showingVideo_) {
            // The controls take their clicks (and a drag along the timeline); a click anywhere
            // else plays or pauses, on release, so a double-click can mean full screen instead.
            SetCapture(hwnd_);
            if (!(video_ && video_->mouseDown(p))) videoPressed_ = true;
            // The bar's file and full screen buttons.
            switch (video_ ? video_->takeAction() : VideoPlayer::Action::None) {
            case VideoPlayer::Action::PreviousFile:
                ReleaseCapture();
                goToFile(-1);
                return 0;
            case VideoPlayer::Action::NextFile:
                ReleaseCapture();
                goToFile(1);
                return 0;
            case VideoPlayer::Action::FullScreen:
                ReleaseCapture();
                setFullScreen(!fullScreen_);
                return 0;
            default: break;
            }
            syncVideoControls();
            return 0;
        }
        if (const int button = barVisible_ ? controlBarHit(p) : -1; button >= 0) {
            command(barButtons_[button].command);
            render();
            return 0;
        }
        if (endPage_ && neighbourPdf(endPage_) && pointInRect(endButton_, p)) {
            goToFile(endPage_);  // Next (or Previous) document
            render();
            return 0;
        }
        if (!current_ || endPage_) return 0;
        SetCapture(hwnd_);
        dragging_ = true;
        didDrag_ = false;
        dragStart_ = dragLast_ = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        selecting_ = (wParam & MK_CONTROL) != 0;  // Ctrl+drag selects an area to crop
        // Drag pans a zoomed-in image; when it all fits, drag draws a rectangle to zoom into.
        zoomBox_ = !selecting_ && !(canPanX() || canPanY());
        if (!selecting_ && holdToZoomEnabled()) {
            holdPending_ = true;
            SetTimer(hwnd_, kHoldTimer, kHoldDelayMs, nullptr);
        }
        return 0;
    }

    case WM_MOUSEMOVE:
        mouseActivity(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        if (endPage_) {
            const bool over = pointInRect(endButton_, POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            if (over != endButtonHover_) {
                endButtonHover_ = over;
                render();
            }
        }
        if (showingVideo_) {
            if (video_) video_->mouseMove(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        }
        if (dragging_) {
            POINT p{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (magnifying_) {
                followMagnifier(p);
                render();
                return 0;
            }
            const bool moved = std::abs(p.x - dragStart_.x) + std::abs(p.y - dragStart_.y) > 4;
            if (holdPending_) {
                if (!moved) return 0;  // still might be a hold
                KillTimer(hwnd_, kHoldTimer);
                holdPending_ = false;
            }
            if (moved) didDrag_ = true;
            if (selecting_) {
                const D2D1_POINT_2F a = toImage(dragStart_.x, dragStart_.y), b = toImage(p.x, p.y);
                const float w = static_cast<float>(orientedWidth()), h = static_cast<float>(orientedHeight());
                selection_ = D2D1_RECT_F{std::clamp(std::min(a.x, b.x), 0.0f, w), std::clamp(std::min(a.y, b.y), 0.0f, h),
                                         std::clamp(std::max(a.x, b.x), 0.0f, w), std::clamp(std::max(a.y, b.y), 0.0f, h)};
                hasSelection_ = didDrag_;
            } else if (!zoomBox_) {
                scrollBy(dragLast_.x - p.x, dragLast_.y - p.y);
            }
            dragLast_ = p;
            render();
        }
        return 0;

    case WM_LBUTTONUP:
        if (showingVideo_) {
            ReleaseCapture();
            const POINT p{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (video_ && video_->scrubbing()) {
                video_->mouseUp(p);
            } else if (videoPressed_ && video_) {
                video_->togglePause();
            }
            videoPressed_ = false;
            syncVideoControls();
            return 0;
        }
        if (dragging_) {
            ReleaseCapture();
            KillTimer(hwnd_, kHoldTimer);
            holdPending_ = false;
            dragging_ = false;
            if (magnifying_) {
                endMagnify();
            } else if (zoomBox_ && didDrag_ && std::abs(dragLast_.x - dragStart_.x) >= 8 && std::abs(dragLast_.y - dragStart_.y) >= 8) {
                zoomToRect(dragStart_.x, dragStart_.y, dragLast_.x, dragLast_.y);
            } else if (selecting_ && (selection_.right - selection_.left < 4 || selection_.bottom - selection_.top < 4)) {
                hasSelection_ = false;
            } else if (!selecting_ && !didDrag_) {
                hasSelection_ = false;  // a plain click clears the selection
            }
            zoomBox_ = false;
            selecting_ = false;
            render();
        }
        return 0;

    case WM_LBUTTONDBLCLK: {
        // Two quick clicks on a button (Next twice, say) are two presses, not a double-click.
        const POINT p{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (showingVideo_ ? video_ && video_->overControls(p) : barVisible_ && controlBarHit(p) >= 0) {
            return handle(WM_LBUTTONDOWN, wParam, lParam);
        }
        if (showingVideo_) {
            // The first click already toggled play/pause; undo that, and switch full screen.
            if (video_ && !video_->overControls(p)) {
                video_->togglePause();
                setFullScreen(!fullScreen_);
            }
            return 0;
        }
        if (!current_ || endPage_) return 0;
        // Toggle between fitting the window and zoomed in at the clicked point: 100% when that's
        // bigger, else (a small image enlarged to fit, or one shown at its size) twice the fit.
        double fit = fitZoom();
        if (zoomMode_ == ZoomMode::Fit || std::abs(zoom_ - fit) < 0.001) {
            setZoom(fit < 0.99 ? 1.0 : fit * 2, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        } else {
            zoomMode_ = ZoomMode::Fit;
            applyZoomMode();
            render();
        }
        return 0;
    }

    case WM_XBUTTONUP:
        go(GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? -1 : 1);
        return TRUE;

    case WM_CONTEXTMENU: {
        int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
        if (x == -1 && y == -1) {  // keyboard menu key
            POINT p{0, 0};
            ClientToScreen(hwnd_, &p);
            x = p.x;
            y = p.y;
        }
        showContextMenu(x, y);
        return 0;
    }

    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        std::vector<std::wstring> paths;
        UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            UINT length = DragQueryFileW(drop, i, nullptr, 0);
            std::wstring path(length, L'\0');
            DragQueryFileW(drop, i, path.data(), length + 1);
            paths.push_back(path);
        }
        DragFinish(drop);
        open(paths);
        return 0;
    }

    case WM_DESTROY: {
        // Remember the window for next time (the windowed position, even if closed full screen).
        WINDOWPLACEMENT placement{sizeof(placement)};
        if (fullScreen_) placement = windowedPlacement_;
        else GetWindowPlacement(hwnd_, &placement);
        settings_.windowRect = placement.rcNormalPosition;
        settings_.maximized = placement.showCmd == SW_SHOWMAXIMIZED;
        settings_.wasFullScreen = fullScreen_;  // for "Open in: as you left it"
        if (video_) {
            // The level you left it at, and whether it was muted, for next time.
            settings_.videoVolume = video_->volume();
            settings_.videoMuted = video_->muted();
        }
        settings_.save();
        if (!pdfPath_.empty()) {
            rememberPdfView();
            // Closing (the close box, Escape...) saves the PDF on screen: its page, zoom and position,
            // for opening it again. Moving on to another file forgets it instead (see showCurrent).
            PdfPlaces::save(pdfPath_, pdfPlace_);
        }
        video_.reset();     // mpv and its windows first, while the parent still exists
        pipeline_.reset();  // stop the workers before the window goes away
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

bool Viewer::onKey(WPARAM key, bool control, bool shift) {
    if (showingVideo_ && videoKey(key, control, shift)) return true;
    if (control && (key == VK_NEXT || key == VK_PRIOR)) {
        // Straight to the next or previous file, even from the middle of a PDF.
        goToFile(key == VK_NEXT ? 1 : -1);
        render();
        return true;
    }
    if (endPage_ && (key == VK_RIGHT || key == VK_DOWN || key == VK_LEFT || key == VK_UP)) {
        // Nothing to pan on the end page: the arrows go back to the document (onward is its button).
        go(key == VK_RIGHT || key == VK_DOWN ? 1 : -1);
        render();
        return true;
    }
    if (endPage_ && key == VK_RETURN) {
        if (neighbourPdf(endPage_)) goToFile(endPage_);  // the end page's button
        render();
        return true;
    }
    double width, height;
    viewSize(width, height);
    const double step = std::max(width, height) * 0.15;
    switch (key) {
    // Arrows pan a zoomed-in image and change image otherwise.
    case VK_RIGHT: if (canPanX()) scrollBy(step, 0); else go(1); break;
    case VK_LEFT: if (canPanX()) scrollBy(-step, 0); else go(-1); break;
    case VK_DOWN: if (canPanY()) scrollBy(0, step); else go(1); break;
    case VK_UP: if (canPanY()) scrollBy(0, -step); else go(-1); break;
    case VK_SPACE: case VK_NEXT: go(1); break;
    case VK_BACK: case VK_PRIOR: go(-1); break;
    case VK_HOME: command(CmdFirst); break;
    case VK_END: command(CmdLast); break;
    case VK_ADD: case VK_OEM_PLUS: command(CmdZoomIn); break;
    case VK_SUBTRACT: case VK_OEM_MINUS: command(CmdZoomOut); break;
    case '0': case VK_NUMPAD0: command(CmdFit); break;
    case '1': case VK_NUMPAD1: command(CmdActual); break;
    case 'F': case VK_F11: command(CmdFullScreen); break;
    case 'R': command(control ? CmdReload : CmdRotateRight); break;
    case 'L': command(CmdRotateLeft); break;
    case 'E': command(CmdAdjustments); break;
    case 'W': command(CmdReveal); break;
    case VK_F2: command(control ? CmdFilename : CmdInfo); break;
    case VK_F4: command(CmdKeepAdjustments); break;
    case VK_F5: command(CmdAutoCorrect); break;
    case VK_DELETE: command(CmdRecycle); break;
    case VK_RETURN:
        if (!hasSelection_) return false;
        command(CmdCrop);
        break;
    case 'S':
        command(control ? CmdSaveAs : CmdSlideshow);
        break;
    case 'C':
        if (!control) return false;
        command(shift ? CmdCopyPath : CmdCopy);
        break;
    case 'O':
        if (!control) return false;
        command(CmdOpen);
        break;
    case 'P':
        if (!control) return false;
        command(CmdPrint);
        break;
    case 'X':
        if (!control) return false;
        command(CmdCopyOriginal);
        break;
    case 'V':
        if (!control) return false;
        command(CmdPaste);
        break;
    case 'N':
        if (!control) return false;
        command(CmdControls);
        break;
    case VK_OEM_4: command(CmdPreviousPage); break;  // [
    case VK_OEM_6: command(CmdNextPage); break;      // ]
    case VK_ESCAPE:
        if (dragging_) {
            ReleaseCapture();
            dragging_ = zoomBox_ = selecting_ = false;
            if (magnifying_) endMagnify();
        } else if (hasSelection_) {
            hasSelection_ = false;
        } else if (slideshow_) {
            setSlideshow(false);
        } else if (settings_.escapeCloses) {
            DestroyWindow(hwnd_);
            return true;
        } else if (fullScreen_) {
            setFullScreen(false);
        }
        break;
    default:
        return false;
    }
    render();
    return true;
}

void Viewer::setFullScreen(bool on) {
    if (on == fullScreen_) return;
    fullScreen_ = on;
    if (on) {
        GetWindowPlacement(hwnd_, &windowedPlacement_);
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor);
        const RECT& r = monitor.rcMonitor;
        // Borderless and covering the whole monitor, taskbar included: no animation, no delay.
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPos(hwnd_, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN);
        if (windowedPlacement_.showCmd == SW_HIDE) windowedPlacement_.showCmd = SW_SHOWNORMAL;
        SetWindowPlacement(hwnd_, &windowedPlacement_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
}

void Viewer::updateTitle() {
    const std::wstring* path = navigator_.current();
    if (!path) {
        SetWindowTextW(hwnd_, L"Glance");
        return;
    }
    std::wstring title = fileName(*path) + L"  -  " + std::to_wstring(navigator_.index() + 1) + L" / " +
                         std::to_wstring(navigator_.count());
    if (showingVideo_) {
        if (video_) {
            if (const std::wstring details = video_->describe(); !details.empty()) title += L"  -  " + details;
        }
    } else if (endPage_) {
        if (Pdf::isPdf(*path)) {
            title += endPage_ > 0 ? L"  -  end of the document (Ctrl+Page Down for the next file)"
                                  : L"  -  start of the document (Ctrl+Page Up for the previous file)";
        } else {
            title += endPage_ > 0 ? L"  -  a PDF next (Ctrl+Page Down to open it)"
                                  : L"  -  a PDF before (Ctrl+Page Up to open it)";
        }
    } else if (current_ && samePath(current_->info.path, *path)) {
        if (current_->info.isPdf) {
            title += L"  -  " + current_->info.pdfPages;
        } else {
            title += L"  -  " + std::to_wstring(current_->info.orientedWidth()) + L" x " +
                     std::to_wstring(current_->info.orientedHeight());
            if (hasPages()) {
                title += L"  -  page " + std::to_wstring(frame_ + 1) + L"/" + std::to_wstring(current_->info.frameCount);
            }
        }
        title += L"  -  " + std::to_wstring(static_cast<int>(std::lround(zoom_ * 100))) + L"%";
        if (edited_ || !adjustments_.isIdentity()) title += L"  -  edited";
    } else if (!waiting_ && showingPdf()) {
        // One page failed; the rest of the document is still there.
        title += L"  -  screen " + std::to_wstring(frame_ + 1) + L" of " + std::to_wstring(pdfScreens_) +
                 L" couldn't be shown (Space for the next)";
    } else if (!waiting_) {
        title += L"  -  can't open this file";
    }
    title += L"  -  Glance";
    SetWindowTextW(hwnd_, title.c_str());
}

void Viewer::showContextMenu(int x, int y) {
    // One layout for every kind of file, so things are always in the same place: moving between
    // files first, then what's particular to pictures, PDFs or videos, then the file itself, the
    // clipboard, display, and Glance. Only what applies to the file on screen is offered.
    enum class Kind { Picture, Pdf, Video };
    const Kind kind = showingVideo_ ? Kind::Video : showingPdf() ? Kind::Pdf : Kind::Picture;
    const bool hasImage = current_ != nullptr;
    const bool hasFile = navigator_.current() != nullptr;
    const bool severalFiles = navigator_.count() > 1;
    auto add = [](HMENU menu, int id, const wchar_t* text, bool enabled = true, bool checked = false) {
        AppendMenuW(menu, MF_STRING | (enabled ? 0 : MF_GRAYED) | (checked ? MF_CHECKED : 0), id, text);
    };
    auto separator = [](HMENU menu) { AppendMenuW(menu, MF_SEPARATOR, 0, nullptr); };
    auto submenu = [](HMENU menu, HMENU child, const wchar_t* text) {
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(child), text);
    };
    HMENU menu = CreatePopupMenu();

    // 1. Moving between files (in a PDF, Page Down turns pages; these always change file).
    add(menu, CmdNextFile, kind == Kind::Pdf ? L"Next file\tCtrl+PgDn" : L"Next file\tPage Down", severalFiles);
    add(menu, CmdPreviousFile, kind == Kind::Pdf ? L"Previous file\tCtrl+PgUp" : L"Previous file\tPage Up", severalFiles);
    HMENU navigation = CreatePopupMenu();
    add(navigation, CmdFirst, L"First file\tHome", severalFiles);
    add(navigation, CmdLast, L"Last file\tEnd", severalFiles);
    separator(navigation);
    add(navigation, CmdLoop, L"Loop through folder", true, settings_.loop);
    submenu(menu, navigation, L"Navigation");
    HMENU order = CreatePopupMenu();
    const wchar_t* orders[] = {L"File name", L"Date modified", L"Date created", L"File size", L"Random"};
    for (int i = 0; i < 5; ++i) add(order, CmdSortBase + i, orders[i], true, static_cast<int>(settings_.sortOrder) == i);
    separator(order);
    add(order, CmdDescending, L"Descending", true, settings_.descending);
    submenu(menu, order, L"Display order");
    HMENU slideshow = CreatePopupMenu();
    add(slideshow, CmdSlideshow, slideshow_ ? L"Stop slideshow\tS" : L"Start slideshow\tS",
        severalFiles || (kind == Kind::Pdf && pdfScreens_ > 1));
    separator(slideshow);
    for (int i = 0; i < static_cast<int>(std::size(kSlideshowChoices)); ++i) {
        std::wstring text = std::to_wstring(kSlideshowChoices[i]) + (kSlideshowChoices[i] == 1 ? L" second" : L" seconds");
        add(slideshow, CmdIntervalBase + i, text.c_str(), true, settings_.slideshowSeconds == kSlideshowChoices[i]);
    }
    submenu(menu, slideshow, L"Slideshow");
    separator(menu);

    // 2. What's particular to this kind of file.
    auto zoomMenu = [&] {
        HMENU zoom = CreatePopupMenu();
        add(zoom, CmdZoomIn, L"Zoom in\t+", hasImage);
        add(zoom, CmdZoomOut, L"Zoom out\t-", hasImage);
        add(zoom, CmdFit, L"Fit to window\t0", hasImage);
        add(zoom, CmdActual, L"Actual size (100%)\t1", hasImage);
        submenu(menu, zoom, L"Zoom");
    };
    if (kind == Kind::Video) {
        const bool open = video_ && video_->isOpen();
        add(menu, CmdPlayPause, open && !video_->paused() ? L"Pause\tSpace" : L"Play\tSpace", open);
        add(menu, CmdMute, L"Mute\tM", open);
        if (open) video_->appendTrackMenus(menu);  // Subtitles, and Audio track when there's a choice
    } else if (kind == Kind::Pdf) {
        add(menu, CmdNextPage, L"Next page\tSpace");
        add(menu, CmdPreviousPage, L"Previous page\tBackspace");
        // The page layouts are right here, not in a submenu: switching between one page and
        // spreads is the thing you do most while reading. The choice is remembered (Glance.ini).
        separator(menu);
        const wchar_t* layouts[] = {L"Automatic layout", L"Single page", L"2 pages", L"2 pages with cover"};
        for (int i = 0; i < 4; ++i) {
            AppendMenuW(menu, MF_STRING | MFT_RADIOCHECK | (settings_.pdfLayout == i ? MF_CHECKED : 0), CmdPdfLayoutBase + i,
                        layouts[i]);
        }
        add(menu, CmdRightToLeft, L"Right to left", true, settings_.pdfRightToLeft);
        separator(menu);
        zoomMenu();
    } else {
        if (hasPages()) {
            add(menu, CmdNextPage, L"Next page\t]");
            add(menu, CmdPreviousPage, L"Previous page\t[");
        }
        zoomMenu();
        HMENU autoZoom = CreatePopupMenu();
        add(autoZoom, CmdEnlarge, L"Enlarge small images to fit", true, settings_.enlargeSmall);
        submenu(menu, autoZoom, L"Auto zoom mode");
        HMENU transform = CreatePopupMenu();
        add(transform, CmdRotateRight, L"Rotate right\tR", hasImage);
        add(transform, CmdRotateLeft, L"Rotate left\tL", hasImage);
        separator(transform);
        add(transform, CmdCrop, L"Crop to selection\tEnter", hasSelection_);
        add(transform, CmdRevert, L"Revert all edits", edited_ || !adjustments_.isIdentity() || quarterTurns_ != 0);
        submenu(menu, transform, L"Transform image");
        HMENU lossless = CreatePopupMenu();
        const bool canLossless = hasImage && !edited_;
        add(lossless, CmdLosslessBase + 0, L"Rotate 90 degrees clockwise", canLossless);
        add(lossless, CmdLosslessBase + 1, L"Rotate 90 degrees counter-clockwise", canLossless);
        add(lossless, CmdLosslessBase + 2, L"Rotate 180 degrees", canLossless);
        add(lossless, CmdLosslessBase + 3, L"Mirror horizontally", canLossless);
        add(lossless, CmdLosslessBase + 4, L"Mirror vertically", canLossless);
        submenu(menu, lossless, L"Lossless JPEG transformations");
        add(menu, CmdAutoCorrect, L"Auto correction\tF5", hasImage, adjustments_.autoCorrect);
        add(menu, CmdAdjustments, L"Adjustments...\tE", hasImage);
        add(menu, CmdKeepAdjustments, L"Keep parameters\tF4", true, settings_.keepAdjustments);
        add(menu, CmdSaveParameters, L"Save parameters to DB", hasFile && !adjustments_.isIdentity());
        add(menu, CmdClearParameters, L"Clear parameters from DB",
            hasFile && ParameterStore::load(*navigator_.current()).has_value());
    }
    separator(menu);

    // 3. The file itself.
    add(menu, CmdOpen, L"Open...\tCtrl+O");
    if (kind == Kind::Picture) add(menu, CmdSaveAs, L"Save processed image...\tCtrl+S", hasImage);
    if (kind == Kind::Pdf) add(menu, CmdSaveAs, L"Save page as image...\tCtrl+S", hasImage);
    if (kind == Kind::Picture) add(menu, CmdPrint, L"Print image...\tCtrl+P", hasImage);
    if (kind == Kind::Pdf) add(menu, CmdPrint, L"Print page...\tCtrl+P", hasImage);
    add(menu, CmdReload, L"Reload\tCtrl+R", hasFile && kind != Kind::Video);
    add(menu, CmdReveal, L"Open containing folder in Explorer\tW", hasFile);
    HMENU date = CreatePopupMenu();
    add(date, CmdDateNow, L"To now", hasFile);
    if (kind == Kind::Picture) add(date, CmdDateTaken, L"To date taken (EXIF)", hasImage && current_->info.takenTime != 0);
    submenu(menu, date, L"Set modification date");
    if (kind == Kind::Picture) add(menu, CmdWallpaper, L"Set as desktop wallpaper", hasFile);
    separator(menu);

    // 4. Clipboard.
    if (kind == Kind::Picture) add(menu, CmdCopy, L"Copy to clipboard\tCtrl+C", hasImage);
    if (kind == Kind::Pdf) add(menu, CmdCopy, L"Copy page to clipboard\tCtrl+C", hasImage);
    if (kind == Kind::Picture) add(menu, CmdCopyOriginal, L"Copy original size image\tCtrl+X", hasImage);
    add(menu, CmdCopyPath, L"Copy file path\tCtrl+Shift+C", hasFile);
    add(menu, CmdPaste, L"Paste from clipboard\tCtrl+V",
        IsClipboardFormatAvailable(CF_HDROP) || IsClipboardFormatAvailable(CF_DIB));
    separator(menu);

    // 5. Display.
    if (kind != Kind::Video) add(menu, CmdInfo, L"Show picture info (EXIF)\tF2", true, settings_.showInfo);
    add(menu, CmdFilename, L"Show filename\tCtrl+F2", true, settings_.showFilename);
    add(menu, CmdControls, L"Show controls\tCtrl+N", true, settings_.showControls);
    if (kind == Kind::Pdf && thumbnailDllPresent()) {
        add(menu, CmdPdfThumbnails, L"Show PDF covers in Explorer", true, thumbnailsRegistered());
    }
    add(menu, CmdFullScreen, L"Full screen\tF11", true, fullScreen_);
    separator(menu);

    // 6. Glance.
    add(menu, CmdRecycle, L"Move to Recycle Bin\tDel", hasFile);
    separator(menu);
    add(menu, CmdSettings, L"Settings...");
    add(menu, CmdFileTypes, L"Make Glance the default app...");
    add(menu, CmdAbout, L"About Glance...");
    separator(menu);
    add(menu, CmdExit, settings_.escapeCloses ? L"Exit\tEsc" : L"Exit");

    int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, hwnd_, nullptr);
    DestroyMenu(menu);  // destroys the submenus too
    if (chosen) {
        command(chosen);
        render();
    }
}

void Viewer::command(int id) {
    if (video_ && video_->trackCommand(id)) return;
    if (id >= CmdSortBase && id < CmdSortBase + 5) {
        settings_.sortOrder = static_cast<SortOrder>(id - CmdSortBase);
        settings_.save();
        applySettings();
        return;
    }
    if (id >= CmdIntervalBase && id < CmdIntervalBase + static_cast<int>(std::size(kSlideshowChoices))) {
        settings_.slideshowSeconds = kSlideshowChoices[id - CmdIntervalBase];
        settings_.save();
        applySettings();
        return;
    }
    if (id >= CmdLosslessBase && id < CmdLosslessBase + 5) {
        losslessTransform(id - CmdLosslessBase);
        return;
    }
    if (id >= CmdPdfLayoutBase && id < CmdPdfLayoutBase + 4) {
        settings_.pdfLayout = id - CmdPdfLayoutBase;
        settings_.save();
        applySettings();
        return;
    }
    switch (id) {
    case CmdOpen: openDialog(); break;
    case CmdSaveAs: saveAs(); break;
    case CmdReload: reload(); break;
    case CmdReveal: revealInExplorer(); break;
    case CmdWallpaper: setAsWallpaper(); break;
    case CmdCopy: copyImage(false); break;
    case CmdCopyOriginal: copyImage(true); break;
    case CmdPrint: printImage(); break;
    case CmdPaste: pasteFromClipboard(); break;
    case CmdDateNow: setModificationDate(false); break;
    case CmdDateTaken: setModificationDate(true); break;
    case CmdNextPage: changePage(1); break;
    case CmdPreviousPage: changePage(-1); break;
    case CmdSaveParameters: saveParameters(); break;
    case CmdClearParameters: clearParameters(); break;
    case CmdControls:
        settings_.showControls = !settings_.showControls;
        settings_.save();
        if (!settings_.showControls) barVisible_ = false;
        break;
    case CmdPdfThumbnails: {
        // Explorer only uses thumbnail handlers registered for all users, so this needs the
        // administrator prompt. Cancelling it changes nothing.
        const bool on = !thumbnailsRegistered();
        if (!runRegsvr32(hwnd_, !on)) {
            if (GetLastError() != ERROR_CANCELLED) {
                MessageBoxW(hwnd_, L"Windows didn't accept the change to PDF thumbnails.", L"Glance", MB_OK | MB_ICONWARNING);
            }
            break;
        }
        MessageBoxW(hwnd_,
                    on ? L"Explorer will now show the first page of each PDF as its thumbnail (in views with "
                         L"medium or larger icons). Press F5 in a folder that's already open."
                       : L"Explorer will no longer show PDF covers.",
                    L"Glance", MB_OK | MB_ICONINFORMATION);
        break;
    }
    case CmdFileTypes: {
        // Registers Glance's file types (for this copy, if another copy or version registered
        // them), then opens Default apps at Glance's page: Windows won't let an app make itself
        // the default, so you choose there.
        if (!FileTypes::registered() && !registerFileTypes()) {
            MessageBoxW(hwnd_, L"Windows didn't accept Glance's file types.", L"Glance", MB_OK | MB_ICONWARNING);
            break;
        }
        FileTypes::openDefaultApps();
        break;
    }
    case CmdCopyPath: copyPath(); break;
    case CmdInfo:
        settings_.showInfo = !settings_.showInfo;
        settings_.save();
        syncVideoControls();
        break;
    case CmdFilename:
        settings_.showFilename = !settings_.showFilename;
        settings_.save();
        syncVideoControls();
        break;
    case CmdNext: go(1); break;
    case CmdNextFile: goToFile(1); break;
    case CmdPreviousFile: goToFile(-1); break;
    case CmdPlayPause: if (video_) video_->togglePause(); break;
    case CmdMute: if (video_) video_->toggleMute(); break;
    case CmdPrevious: go(-1); break;
    case CmdFirst:
        direction_ = 1;
        navigator_.first();
        frame_ = 0;
        arrival_ = 1;
        showCurrent();
        break;
    case CmdLast:
        direction_ = -1;
        navigator_.last();
        frame_ = 0;
        arrival_ = 1;
        showCurrent();
        break;
    case CmdLoop:
        settings_.loop = !settings_.loop;
        settings_.save();
        applySettings();
        break;
    case CmdDescending:
        settings_.descending = !settings_.descending;
        settings_.save();
        applySettings();
        break;
    case CmdSlideshow: setSlideshow(!slideshow_); break;
    case CmdZoomIn: zoomBy(1.25); break;
    case CmdZoomOut: zoomBy(0.8); break;
    case CmdFit:
        zoomMode_ = ZoomMode::Fit;
        applyZoomMode();
        break;
    case CmdActual: {
        double width, height;
        viewSize(width, height);
        setZoom(1, width / 2, height / 2);
        break;
    }
    case CmdEnlarge:
        settings_.enlargeSmall = !settings_.enlargeSmall;
        settings_.save();
        applySettings();
        break;
    case CmdRotateRight:
    case CmdRotateLeft:
        if (!current_) break;
        quarterTurns_ = (quarterTurns_ + (id == CmdRotateRight ? 1 : 3)) % 4;
        hasSelection_ = false;
        centerX_ = orientedWidth() / 2;
        centerY_ = orientedHeight() / 2;
        if (zoomMode_ != ZoomMode::Custom) applyZoomMode(); else clampCenter();
        updateTitle();
        break;
    case CmdCrop: cropToSelection(); break;
    case CmdRevert: revertEdits(); break;
    case CmdAutoCorrect: {
        Adjustments changed = adjustments_;
        changed.autoCorrect = !changed.autoCorrect;
        setAdjustments(changed);
        AdjustmentsDialog::update(adjustments_);
        break;
    }
    case CmdAdjustments:
        if (current_) AdjustmentsDialog::show(hwnd_, adjustments_, [this](const Adjustments& a) { setAdjustments(a); });
        break;
    case CmdKeepAdjustments:
        settings_.keepAdjustments = !settings_.keepAdjustments;
        settings_.save();
        break;
    case CmdRightToLeft:
        settings_.pdfRightToLeft = !settings_.pdfRightToLeft;
        settings_.save();
        applySettings();
        break;
    case CmdFullScreen: setFullScreen(!fullScreen_); break;
    case CmdRecycle:
        if (showingVideo_ && video_) video_->close();  // mpv lets go of the file first
        moveToRecycleBin();
        break;
    case CmdSettings:
        SettingsDialog::show(hwnd_, &settings_, [this] { applySettings(); });
        break;
    case CmdAbout: {
        // With Glance's own icon. What's included depends on the DLLs beside Glance.exe.
        std::wstring text = L"Glance " GLANCE_VERSION_TEXT L"\n"
                            L"Fast picture, PDF and video viewer.\n\n"
                            L"Free software under the GNU General Public License, version 3.\n";
        if (Pdf::available()) text += L"PDFs are read by PDFium (BSD licence).\n";
        if (Video::available()) text += L"Videos are played by libmpv and FFmpeg (GPL).\n";
        text += L"\nhttps://github.com/wards999/Glance";
        MSGBOXPARAMSW box{sizeof(box)};
        box.hwndOwner = hwnd_;
        box.hInstance = GetModuleHandleW(nullptr);
        box.lpszText = text.c_str();
        box.lpszCaption = L"About Glance";
        box.dwStyle = MB_OK | MB_USERICON;
        box.lpszIcon = MAKEINTRESOURCEW(1);
        MessageBoxIndirectW(&box);
        break;
    }
    case CmdExit: DestroyWindow(hwnd_); break;
    }
}

/// After the Settings dialog or a menu toggle changed something.
void Viewer::applySettings() {
    navigator_.wraps = settings_.loop;
    if (settings_.sortOrder != appliedSort_ || settings_.descending != appliedDescending_) {
        appliedSort_ = settings_.sortOrder;
        appliedDescending_ = settings_.descending;
        navigator_.sort(settings_.sortOrder, settings_.descending);
    }
    if (settings_.includePictures != appliedIncludePictures_ || settings_.includeVideos != appliedIncludeVideos_ ||
        settings_.includePdfs != appliedIncludePdfs_) {
        // Which files the folder lists changed: list it again, staying on the file you're viewing.
        appliedIncludePictures_ = settings_.includePictures;
        appliedIncludeVideos_ = settings_.includeVideos;
        appliedIncludePdfs_ = settings_.includePdfs;
        if (const std::wstring* path = navigator_.current()) scanFolder(Navigator::folderOf(*path), *path);
    }
    if (pdfLayout() != appliedPdfLayout_) {
        appliedPdfLayout_ = pdfLayout();
        // Screens count spreads, so find the one that holds the page you were on.
        if (showingPdf() && current_) {
            const int page = current_->info.pdfFirstPage;
            const auto spreads = Pdf::spreads(current_->info.path, pdfLayout());
            frame_ = 0;
            for (size_t i = 0; i < spreads.size(); ++i) {
                if (std::find(spreads[i].begin(), spreads[i].end(), page) != spreads[i].end()) frame_ = static_cast<UINT>(i);
            }
            showCurrent();
        }
    }
    if (slideshow_) SetTimer(hwnd_, kSlideshowTimer, UINT(settings_.slideshowSeconds) * 1000, nullptr);
    if (!settings_.infoInCorner) cornerInfo_ = false;
    if (!settings_.showControls) {
        barVisible_ = false;
        barHover_ = -1;
    }
    if (video_) video_->setOptions(videoOptions());
    syncVideoControls();
    if (pipeline_) pipeline_->setCostLimit(cacheLimit());
    if (zoomMode_ == ZoomMode::Fit) applyZoomMode();
    updateTitle();
    if (current_) prefetchNeighbors();
    render();
}

void Viewer::setSlideshow(bool on) {
    if (on && navigator_.count() < 2 && !showingPdf()) return;
    slideshow_ = on;
    if (on) SetTimer(hwnd_, kSlideshowTimer, UINT(settings_.slideshowSeconds) * 1000, nullptr);
    else KillTimer(hwnd_, kSlideshowTimer);
}

bool Viewer::openDialog() {
    wchar_t buffer[32768] = L"";
    // Everything Glance can open: pictures WIC decodes, plus PDFs and videos when they're there.
    std::vector<std::wstring> sorted;
    for (const std::wstring& extension : supportedExtensions(true, true, true)) sorted.push_back(extension);
    std::sort(sorted.begin(), sorted.end());
    std::wstring patterns;
    for (const std::wstring& extension : sorted) patterns += (patterns.empty() ? L"*." : L";*.") + extension;
    const wchar_t* name = Video::available() ? (Pdf::available() ? L"Pictures, PDFs and videos" : L"Pictures and videos")
                                             : (Pdf::available() ? L"Pictures and PDFs" : L"Pictures");
    std::wstring filter = name;
    filter.push_back(L'\0');
    filter += patterns;
    filter.push_back(L'\0');
    filter += L"All files";
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = static_cast<DWORD>(std::size(buffer));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetOpenFileNameW(&ofn)) return false;
    open({buffer});
    return true;
}

// MARK: - File commands

void Viewer::reload() {
    const std::wstring* path = navigator_.current();
    if (!path) return;
    const std::wstring file = *path;
    pipeline_->invalidate(file);
    forgetGpu(file);
    showCurrent();
}

void Viewer::revealInExplorer() {
    const std::wstring* path = navigator_.current();
    if (!path) return;
    if (PIDLIST_ABSOLUTE item = ILCreateFromPathW(path->c_str())) {
        SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        ILFree(item);
    }
}

void Viewer::setAsWallpaper() {
    const std::wstring* path = navigator_.current();
    if (!path) return;
    std::wstring file = *path;
    SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, file.data(), SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
}

void Viewer::copyPath() {
    const std::wstring* path = navigator_.current();
    if (!path || !OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    const size_t bytes = (path->size() + 1) * sizeof(wchar_t);
    if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        std::memcpy(GlobalLock(memory), path->c_str(), bytes);
        GlobalUnlock(memory);
        SetClipboardData(CF_UNICODETEXT, memory);
    }
    CloseClipboard();
}

void Viewer::copyImage(bool originalSize) {
    if (!current_) return;
    // Upright, as on screen (or at full resolution), with adjustments applied.
    if (originalSize) SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    auto upright = originalSize ? fullResolutionUpright() : Editing::orient(*current_, orientation());
    if (!upright) return;
    if (!adjustments_.isIdentity()) {
        if (auto adjusted = applyAdjustmentsForSaving(*upright)) upright = adjusted;
    }
    if (!OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    const size_t rowBytes = size_t(upright->width) * 4;
    if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + rowBytes * upright->height)) {
        auto* header = static_cast<BITMAPINFOHEADER*>(GlobalLock(memory));
        *header = BITMAPINFOHEADER{};
        header->biSize = sizeof(BITMAPINFOHEADER);
        header->biWidth = static_cast<LONG>(upright->width);
        header->biHeight = static_cast<LONG>(upright->height);  // bottom-up, which every program handles
        header->biPlanes = 1;
        header->biBitCount = 32;
        header->biCompression = BI_RGB;
        auto* bits = reinterpret_cast<uint8_t*>(header + 1);
        for (UINT y = 0; y < upright->height; ++y) {
            std::memcpy(bits + size_t(upright->height - 1 - y) * rowBytes, upright->pixels.get() + size_t(y) * upright->stride, rowBytes);
        }
        GlobalUnlock(memory);
        SetClipboardData(CF_DIB, memory);
    }
    CloseClipboard();
}

void Viewer::printImage() {
    if (!current_) return;
    PRINTDLGW dialog{sizeof(dialog)};
    dialog.hwndOwner = hwnd_;
    dialog.Flags = PD_RETURNDC | PD_NOPAGENUMS | PD_NOSELECTION | PD_USEDEVMODECOPIESANDCOLLATE;
    if (!PrintDlgW(&dialog)) return;
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    auto upright = fullResolutionUpright();
    if (upright && !adjustments_.isIdentity()) {
        if (auto adjusted = applyAdjustmentsForSaving(*upright)) upright = adjusted;
    }
    if (upright) {
        HDC dc = dialog.hDC;
        // As large as fits the printable area, centred, keeping the proportions.
        const double pageW = GetDeviceCaps(dc, HORZRES), pageH = GetDeviceCaps(dc, VERTRES);
        const double scale = std::min(pageW / upright->width, pageH / upright->height);
        const int w = static_cast<int>(upright->width * scale), h = static_cast<int>(upright->height * scale);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = static_cast<LONG>(upright->width);
        info.bmiHeader.biHeight = -static_cast<LONG>(upright->height);
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        const std::wstring name = navigator_.current() ? fileName(*navigator_.current()) : L"Glance";
        DOCINFOW document{sizeof(document)};
        document.lpszDocName = name.c_str();
        if (StartDocW(dc, &document) > 0) {
            StartPage(dc);
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchDIBits(dc, static_cast<int>((pageW - w) / 2), static_cast<int>((pageH - h) / 2), w, h, 0, 0,
                          static_cast<int>(upright->width), static_cast<int>(upright->height), upright->pixels.get(), &info,
                          DIB_RGB_COLORS, SRCCOPY);
            EndPage(dc);
            EndDoc(dc);
        }
    }
    if (dialog.hDC) DeleteDC(dialog.hDC);
    if (dialog.hDevMode) GlobalFree(dialog.hDevMode);
    if (dialog.hDevNames) GlobalFree(dialog.hDevNames);
}

void Viewer::pasteFromClipboard() {
    if (!OpenClipboard(hwnd_)) return;
    std::vector<std::wstring> files;
    std::shared_ptr<Decoded> pasted;
    if (HANDLE drop = GetClipboardData(CF_HDROP)) {
        // Copied files (from Explorer): open them.
        const UINT count = DragQueryFileW(static_cast<HDROP>(drop), 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            const UINT length = DragQueryFileW(static_cast<HDROP>(drop), i, nullptr, 0);
            std::wstring path(length, L'\0');
            DragQueryFileW(static_cast<HDROP>(drop), i, path.data(), length + 1);
            files.push_back(path);
        }
    } else if (HANDLE dib = GetClipboardData(CF_DIB)) {
        // A copied picture: 24- or 32-bit, either row order.
        const auto* header = static_cast<const BITMAPINFOHEADER*>(GlobalLock(dib));
        if (header && (header->biBitCount == 24 || header->biBitCount == 32) &&
            (header->biCompression == BI_RGB || header->biCompression == BI_BITFIELDS) && header->biWidth > 0 &&
            header->biHeight != 0) {
            const UINT width = static_cast<UINT>(header->biWidth);
            const UINT height = static_cast<UINT>(std::abs(header->biHeight));
            const bool bottomUp = header->biHeight > 0;
            const size_t masks = header->biCompression == BI_BITFIELDS && header->biSize == sizeof(BITMAPINFOHEADER) ? 12 : 0;
            const auto* bits = reinterpret_cast<const uint8_t*>(header) + header->biSize + masks + header->biClrUsed * 4;
            const size_t sourceStride = ((size_t(width) * header->biBitCount + 31) / 32) * 4;
            pasted = std::make_shared<Decoded>();
            pasted->width = width;
            pasted->height = height;
            pasted->stride = width * 4;
            pasted->pixels.reset(new (std::nothrow) uint8_t[pasted->bytes()]);
            if (pasted->pixels) {
                const int step = header->biBitCount / 8;
                for (UINT y = 0; y < height; ++y) {
                    const uint8_t* src = bits + size_t(bottomUp ? height - 1 - y : y) * sourceStride;
                    uint8_t* dst = pasted->pixels.get() + size_t(y) * pasted->stride;
                    for (UINT x = 0; x < width; ++x) {
                        dst[x * 4 + 0] = src[x * step + 0];
                        dst[x * 4 + 1] = src[x * step + 1];
                        dst[x * 4 + 2] = src[x * step + 2];
                        dst[x * 4 + 3] = 255;  // clipboard alpha is unreliable; treat as opaque
                    }
                }
            } else {
                pasted.reset();
            }
        }
        if (header) GlobalUnlock(dib);
    }
    CloseClipboard();

    if (pasted) {
        // Everything here works on files, so a pasted picture becomes one, in its own temporary
        // folder so navigation doesn't wander into other temporary files.
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        const std::wstring folder = std::wstring(temp) + L"Glance Pasted " + std::to_wstring(GetTickCount64());
        CreateDirectoryW(folder.c_str(), nullptr);
        const std::wstring path = folder + L"\\Pasted image.png";
        if (Editing::save(*pasted, path, GUID_ContainerFormatPng, 100, L"")) files.push_back(path);
    }
    if (!files.empty()) open(files);
}

void Viewer::setModificationDate(bool toDateTaken) {
    const std::wstring* path = navigator_.current();
    if (!path) return;
    FILETIME time{};
    if (toDateTaken) {
        if (!current_ || !current_->info.takenTime) return;
        time.dwLowDateTime = static_cast<DWORD>(current_->info.takenTime);
        time.dwHighDateTime = static_cast<DWORD>(current_->info.takenTime >> 32);
    } else {
        GetSystemTimeAsFileTime(&time);
    }
    HANDLE file = CreateFileW(path->c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        MessageBoxW(hwnd_, L"The file's date couldn't be changed.", L"Glance", MB_OK | MB_ICONWARNING);
        return;
    }
    SetFileTime(file, nullptr, nullptr, &time);
    CloseHandle(file);
}

void Viewer::saveParameters() {
    if (const std::wstring* path = navigator_.current()) ParameterStore::save(*path, adjustments_);
}

void Viewer::clearParameters() {
    if (const std::wstring* path = navigator_.current()) ParameterStore::clear(*path);
}

// MARK: - Animation and pages

void Viewer::startAnimation() {
    stopAnimation();
    if (!current_ || !current_->info.isGif || current_->info.frameCount < 2) return;
    // Decoding every frame takes a moment for a long GIF; the first frame shows meanwhile.
    const unsigned generation = animationGeneration_;
    const std::wstring path = current_->info.path;
    HWND hwnd = hwnd_;
    std::thread([hwnd, generation, path] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::shared_ptr<Animation> animation;
        {
            Decoder decoder;
            animation = decoder.decodeAnimation(path, kAnimationBudget);
        }
        CoUninitialize();
        PostMessageW(hwnd, WM_APP_ANIMATION, 0, reinterpret_cast<LPARAM>(new AnimationResult{generation, path, animation}));
    }).detach();
}

void Viewer::stopAnimation() {
    ++animationGeneration_;
    KillTimer(hwnd_, kAnimationTimer);
    animation_.reset();
    animationGpu_.reset();
}

void Viewer::showAnimationFrame() {
    if (!animation_ || !context_) return;
    const UINT stride = animation_->stride();
    if (!animationGpu_) {
        // One GPU bitmap, refilled with each frame.
        D2D1_BITMAP_PROPERTIES1 properties{};
        properties.pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
        properties.dpiX = properties.dpiY = 96;
        GpuImage::Tile tile;
        if (FAILED(context_->CreateBitmap(D2D1_SIZE_U{animation_->width, animation_->height}, animation_->frames[0].get(),
                                          stride, &properties, tile.bitmap.put()))) {
            animation_.reset();
            return;
        }
        tile.rect = D2D1_RECT_F{0, 0, float(animation_->width), float(animation_->height)};
        animationGpu_ = std::make_shared<GpuImage>();
        animationGpu_->width = animation_->width;
        animationGpu_->height = animation_->height;
        animationGpu_->tiles.push_back(std::move(tile));
    } else {
        animationGpu_->tiles[0].bitmap->CopyFromMemory(nullptr, animation_->frames[animationFrame_].get(), stride);
    }
    shown_ = animationGpu_;
    render();
    SetTimer(hwnd_, kAnimationTimer, animation_->delaysMs[animationFrame_], nullptr);
}

bool Viewer::hasPages() const {
    return current_ && !current_->info.isPdf && !current_->info.isGif && current_->info.frameCount > 1 &&
           navigator_.current() && samePath(current_->info.path, *navigator_.current());
}

void Viewer::changePage(int delta) {
    if (showingPdf()) {
        go(delta);  // a PDF's pages turn the same way as with Space
        return;
    }
    if (!hasPages()) return;
    const long long target = static_cast<long long>(frame_) + delta;
    if (target < 0 || target >= static_cast<long long>(current_->info.frameCount)) {
        MessageBeep(MB_OK);
        return;
    }
    frame_ = static_cast<UINT>(target);
    showCurrent();
}

// MARK: - Button bar

bool Viewer::ensureIconFont() {
    if (!ensureText()) return false;
    const UINT dpi = GetDpiForWindow(hwnd_);
    if (iconFormat_ && iconFormatDpi_ == dpi) return true;
    iconFormat_.reset();
    // Windows 11's icon font, or Windows 10's.
    ComPtr<IDWriteFontCollection> fonts;
    dwrite_->GetSystemFontCollection(fonts.put(), FALSE);
    UINT32 index = 0;
    BOOL exists = FALSE;
    const wchar_t* family = L"Segoe Fluent Icons";
    if (fonts) fonts->FindFamilyName(family, &index, &exists);
    if (!exists) family = L"Segoe MDL2 Assets";
    dwrite_->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                              16.0f * dpi / 96.0f, L"", iconFormat_.put());
    if (!iconFormat_) return false;
    iconFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    iconFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tipFormat_.reset();
    dwrite_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                              12.0f * dpi / 96.0f, L"", tipFormat_.put());
    if (tipFormat_) tipFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    iconFormatDpi_ = dpi;
    return true;
}

void Viewer::mouseActivity(POINT point) {
    // Windows sends "moves" that aren't (after redraws, for example); only real ones count.
    if (point.x == lastMouse_.x && point.y == lastMouse_.y) return;
    lastMouse_ = point;
    if (cursorHidden_) {
        cursorHidden_ = false;
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
    if (!trackingMouse_) {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
        trackingMouse_ = TrackMouseEvent(&track) != 0;
    }
    double width, height;
    viewSize(width, height);
    const double scale = GetDpiForWindow(hwnd_) / 96.0;
    if (showingVideo_) {
        // A video's controls appear when the mouse moves near the bottom, as over pictures (and
        // stay while it's on them, paused or scrubbing; see syncVideoControls); the info shows
        // while the mouse is in the top-left corner.
        if (settings_.infoInCorner && !dragging_) cornerInfo_ = point.x < 160 * scale && point.y < 120 * scale;
        barVisible_ = settings_.showControls && !dragging_ && point.y > height - 110 * scale;
        syncVideoControls();
        SetTimer(hwnd_, kIdleTimer, kIdleDelayMs, nullptr);
        return;
    }
    // The info shows while the mouse is in the top-left corner (or over the info it brought up).
    bool changed = false;
    if (settings_.infoInCorner && !dragging_) {
        const bool overInfo = cornerInfo_ && point.x >= overlayRect_.left && point.x < overlayRect_.right &&
                              point.y >= overlayRect_.top && point.y < overlayRect_.bottom;
        const bool inCorner = (point.x < 160 * scale && point.y < 120 * scale) || overInfo;
        if (inCorner != cornerInfo_) {
            cornerInfo_ = inCorner;
            changed = true;
        }
    }
    const bool nearBottom = settings_.showControls && current_ && !endPage_ && !dragging_ && point.y > height - 110 * scale;
    const int hover = barVisible_ ? controlBarHit(point) : -1;
    if (nearBottom != barVisible_ || hover != barHover_) {
        barVisible_ = nearBottom || hover >= 0;
        barHover_ = barVisible_ ? hover : -1;
        changed = true;
    }
    if (changed) render();
    SetTimer(hwnd_, kIdleTimer, kIdleDelayMs, nullptr);
}

int Viewer::controlBarHit(POINT point) const {
    for (size_t i = 0; i < barButtons_.size(); ++i) {
        const D2D1_RECT_F& r = barButtons_[i].rect;
        if (point.x >= r.left && point.x < r.right && point.y >= r.top && point.y < r.bottom) return static_cast<int>(i);
    }
    return -1;
}

void Viewer::drawControlBar() {
    if (!ensureIconFont()) return;
    // The navigation buttons: the common commands, one click away.
    struct Button {
        int command;
        const wchar_t* glyph;
        bool text;
    };
    // What each button does, with its key, shown over the button under the mouse.
    const bool pdf = showingPdf();
    auto tip = [&](int command) -> const wchar_t* {
        switch (command) {
        case CmdPreviousFile: return pdf ? L"Previous file (Ctrl+Page Up)" : L"Previous file (Page Up)";
        case CmdNextFile: return pdf ? L"Next file (Ctrl+Page Down)" : L"Next file (Page Down)";
        case CmdPrevious: return L"Previous page (Page Up)";
        case CmdNext: return L"Next page (Page Down)";
        case CmdRotateLeft: return L"Rotate left (L)";
        case CmdRotateRight: return L"Rotate right (R)";
        case CmdZoomOut: return L"Zoom out (-)";
        case CmdZoomIn: return L"Zoom in (+)";
        case CmdFit: return L"Fit to window (0)";
        case CmdActual: return L"Actual size (1)";
        case CmdInfo: return L"Picture info (F2)";
        case CmdAdjustments: return L"Adjustments (E)";
        case CmdSlideshow: return slideshow_ ? L"Stop slideshow (S)" : L"Start slideshow (S)";
        case CmdFullScreen: return fullScreen_ ? L"Leave full screen (F11)" : L"Full screen (F11)";
        default: return nullptr;
        }
    };
    // Previous and next file look the same everywhere (|< >|, as on the video bar); in a PDF,
    // page arrows go between them.
    std::vector<Button> buttons = {
        {CmdPreviousFile, L"\xE892", false}, {CmdNextFile, L"\xE893", false}, {CmdRotateLeft, L"\xE7A7", false},
        {CmdRotateRight, L"\xE7A6", false}, {CmdZoomOut, L"\xE71F", false},   {CmdZoomIn, L"\xE8A3", false},
        {CmdFit, L"\xE9A6", false},       {CmdActual, L"1:1", true},         {CmdInfo, L"\xE946", false},
        {CmdAdjustments, L"\xE9E9", false}, {CmdSlideshow, L"\xE768", false}, {CmdFullScreen, L"\xE740", false},
    };
    if (showingPdf()) {
        buttons.insert(buttons.begin() + 1, {Button{CmdPrevious, L"\xE76B", false}, Button{CmdNext, L"\xE76C", false}});
    }
    double width, height;
    viewSize(width, height);
    const float scale = GetDpiForWindow(hwnd_) / 96.0f;
    const float size = 40 * scale, gap = 4 * scale, pad = 8 * scale;
    const float barWidth = std::size(buttons) * size + (std::size(buttons) - 1) * gap + pad * 2;
    const float left = static_cast<float>(width - barWidth) / 2;
    const float top = static_cast<float>(height) - 20 * scale - size - pad * 2;
    const D2D1_ROUNDED_RECT bar{{left, top, left + barWidth, top + size + pad * 2}, 10 * scale, 10 * scale};
    context_->FillRoundedRectangle(&bar, overlayBrush_.get());

    barButtons_.clear();
    for (size_t i = 0; i < std::size(buttons); ++i) {
        const float x = left + pad + i * (size + gap);
        const D2D1_RECT_F rect{x, top + pad, x + size, top + pad + size};
        barButtons_.push_back(BarButton{buttons[i].command, buttons[i].glyph, buttons[i].text, rect});
        if (static_cast<int>(i) == barHover_) {
            const D2D1_ROUNDED_RECT highlight{rect, 6 * scale, 6 * scale};
            context_->FillRoundedRectangle(&highlight, overlayBrush_.get());
        }
        // The slideshow and full screen buttons show what pressing them does now.
        const wchar_t* glyph = buttons[i].glyph;
        if (buttons[i].command == CmdSlideshow && slideshow_) glyph = L"\xE769";      // pause
        if (buttons[i].command == CmdFullScreen && fullScreen_) glyph = L"\xE73F";    // back to window
        IDWriteTextFormat* format = buttons[i].text ? textFormat_.get() : iconFormat_.get();
        if (buttons[i].text) {
            textFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            textFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        context_->DrawText(glyph, static_cast<UINT32>(wcslen(glyph)), format, &rect, brush_.get(),
                           D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
        if (buttons[i].text) {
            textFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            textFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    }

    // The hovered button's name, in a small label just above the bar (kept inside the window).
    const wchar_t* name = barHover_ >= 0 && barHover_ < static_cast<int>(barButtons_.size())
                              ? tip(barButtons_[barHover_].command) : nullptr;
    ComPtr<IDWriteTextLayout> layout;
    if (name && tipFormat_ &&
        SUCCEEDED(dwrite_->CreateTextLayout(name, static_cast<UINT32>(wcslen(name)), tipFormat_.get(), 1000 * scale,
                                            100 * scale, layout.put()))) {
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        const float padX = 8 * scale, padY = 4 * scale;
        const float boxWidth = metrics.width + padX * 2, boxHeight = metrics.height + padY * 2;
        const D2D1_RECT_F& button = barButtons_[barHover_].rect;
        const float centre = (button.left + button.right) / 2;
        const float boxLeft = std::clamp(centre - boxWidth / 2, 4 * scale, std::max(4 * scale, static_cast<float>(width) - boxWidth - 4 * scale));
        const float boxTop = top - 6 * scale - boxHeight;
        const D2D1_ROUNDED_RECT box{{boxLeft, boxTop, boxLeft + boxWidth, boxTop + boxHeight}, 5 * scale, 5 * scale};
        context_->FillRoundedRectangle(&box, overlayBrush_.get());
        context_->FillRoundedRectangle(&box, overlayBrush_.get());  // twice: easier to read over a bright picture
        context_->DrawTextLayout({boxLeft + padX, boxTop + padY}, layout.get(), brush_.get());
    }
}

void Viewer::moveToRecycleBin() {
    const std::wstring* path = navigator_.current();
    if (!path) return;
    const std::wstring file = *path;
    // Recycle Bin, so it's recoverable; the file list must end with two nulls. A file that can't
    // go there (a network share, or bigger than the bin) would be deleted for good without asking,
    // so FOF_WANTNUKEWARNING makes Windows ask first in that case only.
    std::wstring from = file;
    from.push_back(L'\0');
    SHFILEOPSTRUCTW operation{};
    operation.hwnd = hwnd_;
    operation.wFunc = FO_DELETE;
    operation.pFrom = from.c_str();
    operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING | FOF_SILENT;
    if (SHFileOperationW(&operation) != 0 || operation.fAnyOperationsAborted) return;
    pipeline_->invalidate(file);
    forgetGpu(file);
    navigator_.removeCurrent();
    frame_ = 0;
    showCurrent();
}

// MARK: - Editing

void Viewer::setAdjustments(const Adjustments& adjustments) {
    adjustments_ = adjustments;
    updateTitle();
    render();
}

std::shared_ptr<Decoded> Viewer::fullResolutionUpright() {
    // A cropped picture is already upright; only a rotation since then still needs applying.
    if (edited_) return quarterTurns_ ? Editing::orient(*edited_, orientation()) : edited_;
    if (!current_) return nullptr;
    Decoder decoder;
    auto full = decoder.decode(current_->info.path, current_->frame, DecodeRequest{}, currentKey_.layout);
    return full ? Editing::orient(*full, orientation()) : nullptr;
}

std::shared_ptr<Decoded> Viewer::applyAdjustmentsForSaving(const Decoded& upright) {
    if (!context_ || std::max(upright.width, upright.height) > maxBitmapSize_) return nullptr;
    D2D1_BITMAP_PROPERTIES1 sourceProperties{};
    sourceProperties.pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
    sourceProperties.dpiX = sourceProperties.dpiY = 96;
    D2D1_BITMAP_PROPERTIES1 targetProperties = sourceProperties;
    targetProperties.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
    D2D1_BITMAP_PROPERTIES1 readProperties = sourceProperties;
    readProperties.bitmapOptions = static_cast<D2D1_BITMAP_OPTIONS>(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW);
    const D2D1_SIZE_U size{upright.width, upright.height};
    ComPtr<ID2D1Bitmap1> source, target, readback;
    if (FAILED(context_->CreateBitmap(size, upright.pixels.get(), upright.stride, &sourceProperties, source.put())) ||
        FAILED(context_->CreateBitmap(size, nullptr, 0, &targetProperties, target.put())) ||
        FAILED(context_->CreateBitmap(size, nullptr, 0, &readProperties, readback.put()))) {
        return nullptr;
    }
    // Draw through the same effects as the screen, into an off-screen bitmap of full size.
    ComPtr<ID2D1Image> output;
    if (!applyEffects(source.get(), output)) return nullptr;
    ComPtr<ID2D1Image> screen;
    context_->GetTarget(screen.put());
    context_->SetTarget(target.get());
    context_->BeginDraw();
    const D2D1_MATRIX_3X2_F plain = identity();
    context_->SetTransform(&plain);
    context_->DrawImage(output.get(), nullptr, nullptr, D2D1_INTERPOLATION_MODE_LINEAR, D2D1_COMPOSITE_MODE_SOURCE_COPY);
    HRESULT hr = context_->EndDraw();
    context_->SetTarget(screen.get());
    if (FAILED(hr) || FAILED(readback->CopyFromBitmap(nullptr, target.get(), nullptr))) return nullptr;

    D2D1_MAPPED_RECT mapped{};
    if (FAILED(readback->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return nullptr;
    auto result = std::make_shared<Decoded>();
    result->info = upright.info;
    result->frame = upright.frame;
    result->width = upright.width;
    result->height = upright.height;
    result->stride = upright.width * 4;
    result->pixels.reset(new (std::nothrow) uint8_t[result->bytes()]);
    if (result->pixels) {
        for (UINT y = 0; y < upright.height; ++y) {
            std::memcpy(result->pixels.get() + size_t(y) * result->stride, mapped.bits + size_t(y) * mapped.pitch, result->stride);
        }
    }
    readback->Unmap();
    return result->pixels ? result : nullptr;
}

void Viewer::cropToSelection() {
    if (!hasSelection_ || !current_) return;
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    // Crops work on full-resolution pixels, whatever is on screen.
    auto upright = fullResolutionUpright();
    if (!upright) return;
    const double scale = double(upright->width) / orientedWidth();
    RECT area{static_cast<LONG>(std::floor(selection_.left * scale)), static_cast<LONG>(std::floor(selection_.top * scale)),
              static_cast<LONG>(std::ceil(selection_.right * scale)), static_cast<LONG>(std::ceil(selection_.bottom * scale))};
    auto cropped = Editing::crop(*upright, area);
    if (!cropped) return;
    edited_ = cropped;
    hasSelection_ = false;
    DecodeKey key = keyFor(current_->info.path, current_->frame, DecodeRequest{0, 0, kEditedMarker});
    forgetGpu(current_->info.path);
    show(key, edited_, true);
}

void Viewer::revertEdits() {
    edited_.reset();
    hasSelection_ = false;
    quarterTurns_ = 0;
    setAdjustments(Adjustments{});
    AdjustmentsDialog::update(adjustments_);
    showCurrent();
}

void Viewer::saveAs() {
    const std::wstring* path = navigator_.current();
    if (!path || !current_) return;
    const std::wstring source = *path;
    const bool pdf = current_->info.isPdf;

    std::wstring name = fileName(source);
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) name.resize(dot);
    if (pdf) name += L" - page " + std::to_wstring(current_->info.pdfFirstPage);
    wchar_t file[MAX_PATH * 4] = L"";
    wcsncpy_s(file, name.c_str(), _TRUNCATE);

    const std::wstring extension = Navigator::extensionOf(source);
    const DWORD filter = extension == L"png" ? 2 : (extension == L"tif" || extension == L"tiff") ? 3 : extension == L"bmp" ? 4 : 1;
    const wchar_t* extensions[] = {L"jpg", L"png", L"tif", L"bmp"};
    const GUID containers[] = {GUID_ContainerFormatJpeg, GUID_ContainerFormatPng, GUID_ContainerFormatTiff, GUID_ContainerFormatBmp};
    const std::wstring folder = Navigator::folderOf(source);

    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"JPEG\0*.jpg;*.jpeg\0PNG\0*.png\0TIFF\0*.tif;*.tiff\0BMP\0*.bmp\0";
    ofn.nFilterIndex = filter;
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.lpstrInitialDir = folder.c_str();
    ofn.lpstrDefExt = extensions[filter - 1];
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetSaveFileNameW(&ofn)) return;
    const std::wstring target = file;
    const int format = static_cast<int>(std::clamp<DWORD>(ofn.nFilterIndex, 1, 4)) - 1;

    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    auto upright = fullResolutionUpright();
    if (upright && !adjustments_.isIdentity()) {
        auto adjusted = applyAdjustmentsForSaving(*upright);
        if (!adjusted) {
            MessageBoxW(hwnd_, L"This image is too large to save with adjustments applied.", L"Glance", MB_OK | MB_ICONWARNING);
            return;
        }
        upright = adjusted;
    }
    if (!upright || !Editing::save(*upright, target, containers[format], settings_.saveQuality, pdf ? std::wstring() : source)) {
        MessageBoxW(hwnd_, L"The image couldn't be saved there.", L"Glance", MB_OK | MB_ICONWARNING);
        return;
    }
    if (samePath(target, source)) {
        // The edits are in the file now; show it fresh.
        edited_.reset();
        setAdjustments(Adjustments{});
        AdjustmentsDialog::update(adjustments_);
        reload();
    } else if (samePath(Navigator::folderOf(target), folder)) {
        scanFolder(folder, source);  // so the new file is in the folder listing
    }
}

void Viewer::losslessTransform(int which) {
    if (!current_ || current_->info.isPdf || edited_) return;
    const D2D1_MATRIX_3X2_F transforms[] = {
        matrix(0, 1, -1, 0),   // 90° clockwise
        matrix(0, -1, 1, 0),   // 90° counter-clockwise
        matrix(-1, 0, 0, -1),  // 180°
        matrix(-1, 0, 0, 1),   // mirror horizontally
        matrix(1, 0, 0, -1),   // mirror vertically
    };
    const std::wstring file = current_->info.path;
    const int orientation = Editing::composeOrientation(current_->info.orientation, transforms[which]);
    if (!Editing::rewriteOrientation(file, orientation)) {
        MessageBoxW(hwnd_,
                    L"This file has no orientation tag that can be changed in place, so it can't be turned "
                    L"losslessly.\n\nUse Rotate (R / L) and then Save processed image instead.",
                    L"Glance", MB_OK | MB_ICONINFORMATION);
        return;
    }
    quarterTurns_ = 0;
    reload();
}

// MARK: - Opening and navigation

int Viewer::pdfLayout() const {
    return Pdf::packLayout(settings_.pdfLayout, settings_.pdfRightToLeft);
}

DecodeKey Viewer::keyFor(const std::wstring& path, UINT frame, const DecodeRequest& request) const {
    DecodeKey key{path, frame, request};
    if (Pdf::isPdf(path)) key.layout = pdfLayout();
    return key;
}

bool Viewer::showingPdf() const {
    const std::wstring* path = navigator_.current();
    return pdfScreens_ > 0 && path && samePath(pdfPath_, *path);
}

void Viewer::open(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    frame_ = 0;
    DWORD attributes = GetFileAttributesW(paths[0].c_str());
    if (paths.size() == 1 && attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        scanFolder(paths[0], L"");
    } else if (paths.size() == 1) {
        // Show the file first; list its folder in the background.
        navigator_.setFiles({FileEntry{paths[0]}}, paths[0]);
        showCurrent();
        scanFolder(Navigator::folderOf(paths[0]), paths[0]);
    } else {
        std::vector<FileEntry> files;
        for (const auto& path : paths) files.push_back(Navigator::entryFor(path));
        Navigator::sortEntries(files, settings_.sortOrder, settings_.descending);
        navigator_.setFiles(std::move(files), paths[0]);
        showCurrent();
    }
}

void Viewer::scanFolder(const std::wstring& folder, const std::wstring& selected) {
    HWND hwnd = hwnd_;
    const SortOrder order = settings_.sortOrder;
    const bool descending = settings_.descending;
    // Next/previous visit the kinds ticked in Settings, in the sort order, the same either way.
    const bool withPictures = settings_.includePictures;
    const bool withPdf = settings_.includePdfs;
    const bool withVideo = settings_.includeVideos;
    std::thread([hwnd, folder, selected, order, descending, withPictures, withPdf, withVideo] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto files = Navigator::scan(folder, supportedExtensions(withPictures, withPdf, withVideo));
        // The file you opened is always listed (even a kind that isn't ticked), in its place in the order.
        if (!selected.empty() &&
            std::none_of(files.begin(), files.end(), [&](const FileEntry& f) { return samePath(f.path, selected); })) {
            files.push_back(Navigator::entryFor(selected));
        }
        Navigator::sortEntries(files, order, descending);
        CoUninitialize();
        PostMessageW(hwnd, WM_APP_FOLDER, 0, reinterpret_cast<LPARAM>(new FolderResult{selected, std::move(files)}));
    }).detach();
}

DecodeRequest Viewer::openingRequest() const {
    // Enough pixels to fit the window, rounded up so small resizes still hit decoded-ahead images.
    double width, height;
    viewSize(width, height);
    auto bucket = [](double pixels) { return std::max(1u, static_cast<UINT>(std::ceil(pixels / 256.0))) * 256u; };
    return DecodeRequest{bucket(width), bucket(height), 0};
}

void Viewer::go(int delta) {
    // A held key repeats faster than pages can be drawn once you're past those drawn ahead. Each
    // repeat moved on from the page still on its way, so nothing new appeared until you let go,
    // and then you'd skipped them all. Now a repeat waits for the page to be on screen: holding
    // the key goes through the pages as fast as they can be shown, every one of them.
    if (keyRepeating_ && waiting_) return;
    trace(delta > 0 ? "go: next" : "go: previous");
    direction_ = delta < 0 ? -1 : 1;
    // Between a PDF and the file next to it, whichever way, comes the end page, and that's as far
    // as next/previous go: the other file is a button there, or Ctrl+Page Down, so you never land
    // in (or out of) a document without noticing.
    if (endPage_) {
        if ((delta > 0) == (endPage_ > 0)) return;  // no further this way
        endPage_ = 0;  // back to the page (or picture) behind it
        if (endLeftVideo_) {
            endLeftVideo_ = false;
            showCurrent();  // the movie it replaced
            return;
        }
        updateTitle();
        render();
        return;
    }
    // A photo or movie with a PDF next to it.
    if (!showingPdf() && (delta == 1 || delta == -1)) {
        const std::wstring* now = navigator_.current();
        const std::wstring* other = navigator_.at(delta);
        if (now && other && !samePath(*now, *other) && !Pdf::isPdf(*now) && Pdf::isPdf(*other)) {
            showEndPage(delta);
            return;
        }
    }
    // In a PDF, pages turn; past the last one (or before the first) is the end page.
    if (showingPdf()) {
        const long long target = static_cast<long long>(frame_) + delta;
        if (target >= 0 && target < static_cast<long long>(pdfScreens_)) {
            carryZoomForPageTurn(delta > 0);
            frame_ = static_cast<UINT>(target);
            showCurrent();
            return;
        }
        const int side = target == static_cast<long long>(pdfScreens_) ? 1 : target == -1 ? -1 : 0;
        if (side && side == delta && current_ && current_->info.isPdf) {
            showEndPage(side);
            return;
        }
    }
    goToFile(delta);
}

void Viewer::showEndPage(int side) {
    if (showingVideo_) {
        leaveVideo();  // it stops; going back opens it again
        endLeftVideo_ = true;
    }
    endPage_ = side;
    coverKeys_.clear();
    endButtonHover_ = false;
    hasSelection_ = false;
    if (magnifying_) endMagnify();
    updateTitle();
    render();
}

void Viewer::goToFile(int delta) {
    if (!navigator_.move(delta)) {
        MessageBeep(MB_OK);
        return;
    }
    frame_ = 0;
    arrival_ = delta > 0 ? 1 : -1;
    showCurrent();
}

/// The file the end page's button goes to: the next (side 1) or previous one, if there is one.
const std::wstring* Viewer::neighbourPdf(int side) const {
    const std::wstring* now = navigator_.current();
    const std::wstring* other = navigator_.at(side);
    if (!now || !other || samePath(*now, *other)) return nullptr;
    return other;
}

void Viewer::rememberPdfView() {
    pdfPlace_.zoom = 0;
    pdfPlace_.centerX = pdfPlace_.centerY = 0.5;
    if (!settings_.rememberPdfZoom || !current_ || !current_->info.isPdf || !samePath(current_->info.path, pdfPath_)) return;
    // While holding to zoom, the view to come back to is the one before the press.
    const ZoomMode mode = magnifying_ ? savedMode_ : zoomMode_;
    if (mode != ZoomMode::Custom) return;  // fitted: nothing to remember
    const double fit = fitZoom();
    if (fit <= 0) return;
    pdfPlace_.zoom = (magnifying_ ? savedZoom_ : zoom_) / fit;
    pdfPlace_.centerX = (magnifying_ ? savedCenterX_ : centerX_) / orientedWidth();
    pdfPlace_.centerY = (magnifying_ ? savedCenterY_ : centerY_) / orientedHeight();
}

void Viewer::showCurrent() {
    const int arrival = std::exchange(arrival_, 0);  // see arrival_
    const std::wstring* path = navigator_.current();
    endPage_ = 0;
    endLeftVideo_ = false;
    if (waiting_) pipeline_->drop(wantedKey_);
    edited_.reset();
    hasSelection_ = false;
    if (!settings_.keepAdjustments && !adjustments_.isIdentity()) {
        adjustments_ = Adjustments{};
        AdjustmentsDialog::update(adjustments_);
    }
    if (path) {
        // Adjustments saved for this picture ("Save parameters to DB") come back with it.
        if (auto saved = ParameterStore::load(*path)) {
            adjustments_ = *saved;
            AdjustmentsDialog::update(adjustments_);
        }
    }
    if (!path) {
        if (showingVideo_) leaveVideo();
        stopAnimation();
        waiting_ = false;
        pdfScreens_ = 0;
        current_.reset();
        shown_.reset();
        updateTitle();
        render();
        return;
    }
    if (!pdfPath_.empty() && !samePath(*path, pdfPath_)) {
        // Moved on from a PDF (to a movie too): it forgets where you were, and opens at its start
        // next time. A place is kept only when Glance closes on a PDF.
        PdfPlaces::save(pdfPath_, PdfPlaces::Place{});
        pdfPath_.clear();
        pdfScreens_ = 0;
    }
    if (isVideoFile(*path)) {
        showVideo(*path);
        return;
    }
    if (showingVideo_) leaveVideo();
    if (pdfPath_.empty() && Pdf::isPdf(*path) && arrival) {
        // Moved to from another file (Next document, Ctrl+Page Down...): from the start, or moving
        // back, the end, as if the pages ran on. Where you left it is for opening it directly.
        pdfPath_ = *path;
        pdfPlace_ = PdfPlaces::Place{};
        frame_ = 0;
        restorePdfView_ = announceResume_ = false;
        if (arrival < 0) {
            const auto spreads = Pdf::spreads(*path, pdfLayout());
            if (!spreads.empty()) frame_ = static_cast<UINT>(spreads.size() - 1);
        }
    }
    if (pdfPath_.empty() && Pdf::isPdf(*path)) {
        // Opening a PDF: where you left it.
        pdfPath_ = *path;
        pdfPlace_ = PdfPlaces::load(*path).value_or(PdfPlaces::Place{});
        frame_ = 0;
        restorePdfView_ = settings_.rememberPdfZoom && pdfPlace_.zoom > 0;
        announceResume_ = pdfPlace_.page > 1;
        if (pdfPlace_.page > 1) {
            if (pdfPlace_.layout == pdfLayout()) {
                frame_ = static_cast<UINT>(pdfPlace_.screen);
            } else {
                // The layout changed since: find the screen that holds that page now.
                const auto spreads = Pdf::spreads(*path, pdfLayout());
                for (size_t i = 0; i < spreads.size(); ++i) {
                    if (std::find(spreads[i].begin(), spreads[i].end(), pdfPlace_.page) != spreads[i].end()) frame_ = static_cast<UINT>(i);
                }
            }
        }
    }
    DecodeKey key = keyFor(*path, frame_, openingRequest());
    wantedKey_ = key;
    levelKey_ = {};
    if (auto hit = pipeline_->cached(key)) {
        // Decoded ahead: on screen in the same message as the key press.
        waiting_ = false;
        busy_ = false;
        KillTimer(hwnd_, kBusyTimer);
        // Turning a page while zoomed in: the page as sharp as the zoom needs, when it was
        // rendered ahead too (prefetchNeighbors), rather than the fitted one enlarged.
        if (carryZoom_ && hit->info.isPdf) {
            const UINT level = sharpLevel(*hit, carriedZoom_);
            const DecodeKey sharpKey = keyFor(*path, frame_, DecodeRequest{0, 0, level});
            if (level > hit->longSide()) {
                if (auto sharp = pipeline_->cached(sharpKey)) {
                    show(sharpKey, sharp, true);
                    prefetchNeighbors();
                    return;
                }
            }
        }
        show(key, hit, true);
        prefetchNeighbors();
        return;
    }
    // Keep the previous picture up until the new one is ready.
    waiting_ = true;
    pipeline_->load(key);
    SetTimer(hwnd_, kBusyTimer, kBusyDelayMs, nullptr);
    updateTitle();
}

void Viewer::show(const DecodeKey& key, const std::shared_ptr<Decoded>& image, bool resetView) {
    current_ = image;
    currentKey_ = key;
    const PdfPlaces::Place arrivedAt = pdfPlace_;  // what was remembered, before this page replaces it
    if (image->info.isPdf) {
        pdfPath_ = image->info.path;
        pdfScreens_ = image->info.frameCount;
        pdfPlace_ = PdfPlaces::Place{image->info.pdfFirstPage, static_cast<int>(frame_), pdfLayout()};
    }
    if (resetView) stopAnimation();
    shown_ = context_ ? gpuFor(key, image) : nullptr;
    if (resetView) {
        if (image->info.isGif && image->info.frameCount > 1) startAnimation();
        quarterTurns_ = 0;
        zoomMode_ = ZoomMode::Fit;
        requestedLevel_ = 0;
        magnifying_ = false;
        applyZoomMode();
        if (carryZoom_) {
            // Turning a page while zoomed in: same zoom, opened at the corner where reading continues.
            carryZoom_ = false;
            zoom_ = carriedZoom_;
            zoomMode_ = ZoomMode::Custom;
            centerX_ = carryRight_ ? orientedWidth() : 0;
            centerY_ = carryBottom_ ? orientedHeight() : 0;
            clampCenter();
        }
        if (image->info.isPdf && restorePdfView_) {
            // Back in a PDF you'd zoomed into: the same zoom (relative to the window) and place.
            restorePdfView_ = false;
            zoom_ = std::clamp(arrivedAt.zoom * fitZoom(), 0.01, 32.0);
            zoomMode_ = ZoomMode::Custom;
            centerX_ = arrivedAt.centerX * orientedWidth();
            centerY_ = arrivedAt.centerY * orientedHeight();
            clampCenter();
        }
        if (image->info.isPdf && announceResume_) {
            announceResume_ = false;
            showNotice(L"Resuming from page " + std::to_wstring(image->info.pdfFirstPage));
        }
    } else {
        clampCenter();
    }
    updateTitle();
    if (context_) {
        render();
    } else {
        // GPU not ready yet: paint with GDI right now rather than waiting for it.
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
    }
    requestResolutionIfNeeded();
}

void Viewer::onDecoded(std::unique_ptr<DecodeResult> result) {
    if (waiting_ && result->key == wantedKey_) {
        trace("decode delivered");
        waiting_ = false;
        busy_ = false;
        KillTimer(hwnd_, kBusyTimer);
        if (result->image) {
            show(result->key, result->image, true);
        } else if (Pdf::isPdf(result->key.path) && Pdf::needsPassword(result->key.path)) {
            // Locked PDF: ask, then try again. A wrong password asks again; Cancel leaves it.
            static std::wstring lastAsked;
            const bool retry = samePath(lastAsked, result->key.path);
            lastAsked = result->key.path;
            if (auto password = PasswordDialog::ask(hwnd_, fileName(result->key.path), retry)) {
                Pdf::setPassword(result->key.path, *password);
                pipeline_->invalidate(result->key.path);
                forgetGpu(result->key.path);
                showCurrent();
                return;
            }
            lastAsked.clear();
            current_.reset();
            shown_.reset();
            updateTitle();
            render();
        } else {
            current_.reset();
            shown_.reset();
            updateTitle();
            render();
        }
        prefetchNeighbors();
        return;
    }
    if (!result->image) return;
    if (endPage_ && std::find(coverKeys_.begin(), coverKeys_.end(), result->key) != coverKeys_.end()) {
        render();  // a picture for the end page
        return;
    }
    if (current_ && !edited_ && result->key == levelKey_ && result->image->longSide() > current_->longSide()) {
        show(result->key, result->image, false);  // sharper pixels for the zoomed view
        if (showingPdf()) prefetchNeighbors();     // and the pages either side at that zoom
        return;
    }
    // Decoded ahead: upload it now, while idle, so showing it later is only a draw.
    if (context_ && std::find(prefetchKeys_.begin(), prefetchKeys_.end(), result->key) != prefetchKeys_.end()) {
        gpuFor(result->key, result->image);
        // The other PDF's cover, for the page between PDFs that's waiting for it.
        if (const std::wstring* other = endPage_ ? neighbourPdf(endPage_) : nullptr; other && samePath(result->key.path, *other)) {
            render();
        }
    }
}

void Viewer::prefetchNeighbors() {
    std::vector<DecodeKey> keys;
    const DecodeRequest request = openingRequest();
    // Mostly in the direction of travel, plus one behind.
    std::vector<int> offsets;
    const int ahead = showingPdf() && settings_.prefetchCount > 0 ? std::max(settings_.prefetchCount, kPdfPrefetch)
                                                                    : settings_.prefetchCount;
    for (int i = 1; i <= ahead; ++i) offsets.push_back(i * direction_);
    if (!offsets.empty()) offsets.insert(offsets.begin() + std::min<size_t>(2, offsets.size()), -direction_);
    const std::wstring* now = navigator_.current();
    const bool pdf = showingPdf();
    for (int offset : offsets) {
        DecodeKey key;
        const long long page = static_cast<long long>(frame_) + offset;
        if (pdf && page >= 0 && page < static_cast<long long>(pdfScreens_)) {
            key = keyFor(*now, static_cast<UINT>(page), request);  // the PDF's other pages
        } else {
            const std::wstring* path = navigator_.at(offset);
            if (!path || (now && samePath(*path, *now))) continue;
            if (isVideoFile(*path)) {
                // Videos aren't decoded ahead (that's what keeps browsing past them instant), but
                // one right next to you gets the player ready, so it opens without a pause.
                if ((offset == 1 || offset == -1) && !video_) {
                    video_ = std::make_unique<VideoPlayer>(hwnd_, WM_APP_VIDEO, WM_APP_VIDEO_PREVIEW);
                    video_->setOptions(videoOptions());
                    video_->warm();
                }
                continue;
            }
            key = keyFor(*path, 0, request);
        }
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    }
    // Reading a PDF zoomed in: the next two screens and the one behind at that zoom too, first,
    // so a page turn lands on sharp pages instead of waiting for them (about 64 MB each for a
    // magazine spread at 2.5x, so only these three).
    if (pdf && current_ && !edited_ && zoomMode_ == ZoomMode::Custom && std::min(zoom_, 1.0) > fitZoom() * 1.02) {
        const DecodeRequest sharp{0, 0, sharpLevel(*current_, zoom_)};
        std::vector<DecodeKey> zoomed;
        for (int offset : {direction_, 2 * direction_, -direction_}) {
            const long long page = static_cast<long long>(frame_) + offset;
            if (page >= 0 && page < static_cast<long long>(pdfScreens_)) zoomed.push_back(keyFor(*now, static_cast<UINT>(page), sharp));
        }
        keys.insert(keys.begin(), zoomed.begin(), zoomed.end());
    }
    prefetchKeys_ = keys;
    pipeline_->prefetch(keys);
}

// MARK: - Videos

bool Viewer::isVideoFile(const std::wstring& path) const {
    return Video::available() && Video::isVideo(path);
}

VideoPlayer::Options Viewer::videoOptions() const {
    VideoPlayer::Options options;
    options.autoplay = settings_.videoAutoplay;
    options.previews = settings_.videoPreviews;
    options.loopShort = settings_.videoLoopShort;
    options.alwaysSubtitles = settings_.subtitleMode == 1;
    options.subtitleLanguage = settings_.subtitleLanguage;
    options.volume = settings_.videoVolume;
    options.muted = settings_.videoMuted;
    return options;
}

void Viewer::showVideo(const std::wstring& path) {
    // Nothing of the picture machinery applies: no decoding, no zoom, no adjustments.
    waiting_ = false;
    busy_ = false;
    KillTimer(hwnd_, kBusyTimer);
    stopAnimation();
    current_.reset();
    shown_.reset();
    pdfScreens_ = 0;
    hasSelection_ = false;
    if (!video_) {
        video_ = std::make_unique<VideoPlayer>(hwnd_, WM_APP_VIDEO, WM_APP_VIDEO_PREVIEW);
        video_->setOptions(videoOptions());
    }
    showingVideo_ = true;
    videoPath_ = path;
    // Plays at once, except while a key is held down to skim: then it waits until you stop,
    // so videos you pass on the way don't each start up.
    const bool playNow = settings_.videoAutoplay && !keyRepeating_;
    KillTimer(hwnd_, kVideoPlayTimer);
    if (!video_->open(path, playNow)) {
        // libmpv-2.dll couldn't be loaded: say so rather than showing nothing.
        showingVideo_ = false;
        render();
        SetWindowTextW(hwnd_, (fileName(path) + L"  -  can't play videos (libmpv-2.dll is missing or damaged)  -  Glance").c_str());
        return;
    }
    if (settings_.videoAutoplay && !playNow) SetTimer(hwnd_, kVideoPlayTimer, kVideoPlayDelayMs, nullptr);
    SetTimer(hwnd_, kVideoTickTimer, 250, nullptr);
    SetFocus(hwnd_);  // keys stay with Glance, not mpv's window
    syncVideoControls();  // the file name box, for this file
    render();
    updateTitle();
    prefetchNeighbors();
}

void Viewer::leaveVideo() {
    KillTimer(hwnd_, kVideoPlayTimer);
    KillTimer(hwnd_, kVideoTickTimer);
    showingVideo_ = false;
    videoPressed_ = false;
    if (GetCapture() == hwnd_) ReleaseCapture();
    if (video_) video_->close();
}

void Viewer::syncVideoControls() {
    if (!showingVideo_ || !video_) return;
    const bool busy = video_->scrubbing() || video_->paused() || video_->overControls(lastMouse_);
    video_->setFullScreen(fullScreen_);
    video_->setControlsVisible(settings_.showControls && (barVisible_ || busy));
    // The file name, as over pictures: the video window covers what render() draws.
    std::wstring label;
    if (const std::wstring* path = navigator_.current(); path && (settings_.showFilename || showingFullInfo())) {
        const std::wstring position = std::to_wstring(navigator_.index() + 1) + L" / " + std::to_wstring(navigator_.count());
        label = showingFullInfo() ? fileName(*path) + L"\n" + position + L"\n" + video_->describe()
                                  : fileName(*path) + L"    " + position;
    }
    video_->setLabel(label);
}

bool Viewer::videoKey(WPARAM key, bool control, bool shift) {
    if (!video_) return false;
    switch (key) {
    case VK_SPACE: video_->togglePause(); break;
    // Arrows move through the video; Page Up/Down, Backspace and the wheel still change file.
    // Shift steps one frame at a time (held, it keeps stepping); Ctrl+Shift jumps 30 seconds.
    case VK_LEFT:
        if (shift && !control) video_->frameStep(false);
        else video_->seekBy(shift ? -30 : control ? -1 : -5);
        break;
    case VK_RIGHT:
        if (shift && !control) video_->frameStep(true);
        else video_->seekBy(shift ? 30 : control ? 1 : 5);
        break;
    case VK_UP: video_->changeVolume(5); break;
    case VK_DOWN: video_->changeVolume(-5); break;
    case 'M': video_->toggleMute(); break;
    case 'J': video_->cycleSubtitles(!shift); break;  // as in mpv
    case 'V':
        if (control) return false;  // Ctrl+V is still Paste
        video_->toggleSubtitles();
        break;
    case VK_OEM_COMMA: video_->frameStep(false); break;   // ,
    case VK_OEM_PERIOD: video_->frameStep(true); break;   // .
    default: return false;
    }
    syncVideoControls();
    return true;
}

UINT Viewer::sharpLevel(const Decoded& image, double zoom) {
    const UINT full = image.info.longSide();
    return Decoder::halvingLevel(full, static_cast<UINT>(std::ceil(full * std::min(zoom, 1.0))));
}

void Viewer::requestResolutionIfNeeded() {
    if (!current_ || edited_ || animation_ || (current_->info.isGif && current_->info.frameCount > 1)) return;
    const UINT full = current_->info.longSide();
    const UINT have = current_->longSide();
    if (have >= full) return;
    const double needed = full * std::min(zoom_, 1.0);
    if (needed <= have * 1.02) return;
    UINT level = sharpLevel(*current_, zoom_);
    if (level <= requestedLevel_ || level <= have) return;
    requestedLevel_ = level;
    levelKey_ = keyFor(current_->info.path, current_->frame, DecodeRequest{0, 0, level});
    pipeline_->load(levelKey_);
}

// MARK: - Hold to zoom

bool Viewer::holdToZoomEnabled() const {
    return current_ && (settings_.holdToZoom == 2 || (settings_.holdToZoom == 1 && current_->info.isPdf));
}

void Viewer::beginMagnify() {
    if (!current_ || magnifying_) return;
    magnifying_ = true;
    zoomBox_ = false;
    savedZoom_ = zoom_;
    savedCenterX_ = centerX_;
    savedCenterY_ = centerY_;
    savedMode_ = zoomMode_;
    zoom_ = std::min(zoom_ * settings_.holdZoomPercent / 100.0, 32.0);
    zoomMode_ = ZoomMode::Custom;
    POINT mouse;
    GetCursorPos(&mouse);
    ScreenToClient(hwnd_, &mouse);
    followMagnifier(mouse);
    updateTitle();
    render();
    // Sharp pixels for the magnified view replace the stretched ones when they're ready.
    requestResolutionIfNeeded();
}

void Viewer::followMagnifier(POINT point) {
    // Moving across the window moves across the whole page: the point that was under the
    // mouse before magnifying stays under it.
    double width, height;
    viewSize(width, height);
    const double imageX = savedCenterX_ + (point.x - width / 2) / savedZoom_;
    const double imageY = savedCenterY_ + (point.y - height / 2) / savedZoom_;
    centerX_ = imageX - (point.x - width / 2) / zoom_;
    centerY_ = imageY - (point.y - height / 2) / zoom_;
    clampCenter();
}

void Viewer::endMagnify() {
    magnifying_ = false;
    zoom_ = savedZoom_;
    centerX_ = savedCenterX_;
    centerY_ = savedCenterY_;
    zoomMode_ = savedMode_;
    if (zoomMode_ != ZoomMode::Custom) applyZoomMode(); else clampCenter();
    updateTitle();
}

void Viewer::carryZoomForPageTurn(bool forward) {
    if (zoomMode_ == ZoomMode::Fit || !(canPanX() || canPanY())) return;
    carryZoom_ = true;
    carriedZoom_ = zoom_;
    // Forward opens at the top-left (top-right for right to left); back opens where that page ends.
    carryRight_ = forward == settings_.pdfRightToLeft;
    carryBottom_ = !forward;
}

// MARK: - Geometry

void Viewer::viewSize(double& width, double& height) const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    if (!IsWindowVisible(hwnd_) && (settings_.startFullScreen() || settings_.maximized)) {
        // Starting up: the file is opened before the window is shown, so measure for the size it's
        // about to be. Otherwise the first page fits the saved window, and is drawn again (and
        // visibly swapped) a moment later when the window goes full screen or maximised.
        MONITORINFO monitor{sizeof(monitor)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor)) {
            client = settings_.startFullScreen() ? monitor.rcMonitor : monitor.rcWork;
            if (!settings_.startFullScreen()) client.bottom -= GetSystemMetrics(SM_CYCAPTION);  // the title bar
        }
    }
    width = std::max<LONG>(client.right - client.left, 1);
    height = std::max<LONG>(client.bottom - client.top, 1);
}

D2D1_MATRIX_3X2_F Viewer::orientation() const {
    D2D1_MATRIX_3X2_F m = Editing::exifMatrix(current_ ? current_->info.orientation : 1);
    for (int i = 0; i < quarterTurns_; ++i) m = Editing::multiply(m, matrix(0, 1, -1, 0));
    return m;
}

double Viewer::orientedWidth() const {
    if (!current_) return 1;
    return orientation()._11 == 0 ? current_->info.height : current_->info.width;
}

double Viewer::orientedHeight() const {
    if (!current_) return 1;
    return orientation()._11 == 0 ? current_->info.width : current_->info.height;
}

double Viewer::fitZoom() const {
    double width, height;
    viewSize(width, height);
    double fit = std::min(width / orientedWidth(), height / orientedHeight());
    return settings_.enlargeSmall ? fit : std::min(fit, 1.0);
}

void Viewer::applyZoomMode() {
    if (!current_) return;
    if (zoomMode_ == ZoomMode::Fit) zoom_ = fitZoom();
    if (zoomMode_ == ZoomMode::Actual) zoom_ = 1;
    if (zoomMode_ != ZoomMode::Custom) {
        centerX_ = orientedWidth() / 2;
        centerY_ = orientedHeight() / 2;
    }
    clampCenter();
    updateTitle();
}

void Viewer::clampCenter() {
    double width, height;
    viewSize(width, height);
    const double halfW = width / 2 / zoom_, halfH = height / 2 / zoom_;
    const double ow = orientedWidth(), oh = orientedHeight();
    centerX_ = ow <= halfW * 2 ? ow / 2 : std::clamp(centerX_, halfW, ow - halfW);
    centerY_ = oh <= halfH * 2 ? oh / 2 : std::clamp(centerY_, halfH, oh - halfH);
}

bool Viewer::canPanX() const {
    double width, height;
    viewSize(width, height);
    return current_ && orientedWidth() * zoom_ > width + 0.5;
}

bool Viewer::canPanY() const {
    double width, height;
    viewSize(width, height);
    return current_ && orientedHeight() * zoom_ > height + 0.5;
}

D2D1_POINT_2F Viewer::toImage(double x, double y) const {
    double width, height;
    viewSize(width, height);
    return D2D1_POINT_2F{static_cast<float>(centerX_ + (x - width / 2) / zoom_), static_cast<float>(centerY_ + (y - height / 2) / zoom_)};
}

D2D1_POINT_2F Viewer::toView(double x, double y) const {
    double width, height;
    viewSize(width, height);
    return D2D1_POINT_2F{static_cast<float>(width / 2 + (x - centerX_) * zoom_), static_cast<float>(height / 2 + (y - centerY_) * zoom_)};
}

void Viewer::setZoom(double zoom, double anchorX, double anchorY) {
    if (!current_) return;
    double width, height;
    viewSize(width, height);
    zoom = std::clamp(zoom, std::min(fitZoom(), 1.0) / 8, 32.0);
    // Keep the image point under the anchor where it is.
    const double imageX = centerX_ + (anchorX - width / 2) / zoom_;
    const double imageY = centerY_ + (anchorY - height / 2) / zoom_;
    zoom_ = zoom;
    zoomMode_ = ZoomMode::Custom;
    centerX_ = imageX - (anchorX - width / 2) / zoom_;
    centerY_ = imageY - (anchorY - height / 2) / zoom_;
    clampCenter();
    updateTitle();
    render();
    requestResolutionIfNeeded();
}

void Viewer::zoomBy(double factor) {
    if (!current_) return;
    double target = zoom_ * factor;
    if ((zoom_ < 1 && target > 1) || (zoom_ > 1 && target < 1)) target = 1;  // stop at 100% on the way
    const double fit = fitZoom();
    if (factor < 1 && zoom_ > fit + 1e-4 && target < fit) {
        zoomMode_ = ZoomMode::Fit;
        applyZoomMode();
        return;
    }
    double width, height;
    viewSize(width, height);
    setZoom(target, width / 2, height / 2);
}

void Viewer::zoomToRect(double x0, double y0, double x1, double y1) {
    double width, height;
    viewSize(width, height);
    const D2D1_POINT_2F a = toImage(std::min(x0, x1), std::min(y0, y1));
    const D2D1_POINT_2F b = toImage(std::max(x0, x1), std::max(y0, y1));
    zoom_ = std::clamp(std::min(width / (b.x - a.x), height / (b.y - a.y)), 0.01, 32.0);
    zoomMode_ = ZoomMode::Custom;
    centerX_ = (a.x + b.x) / 2;
    centerY_ = (a.y + b.y) / 2;
    clampCenter();
    updateTitle();
    requestResolutionIfNeeded();
}

void Viewer::scrollBy(double dx, double dy) {
    if (!current_) return;
    centerX_ += dx / zoom_;
    centerY_ += dy / zoom_;
    clampCenter();
}

D2D1_MATRIX_3X2_F Viewer::imageTransform() const {
    double width, height;
    viewSize(width, height);
    const double bitmapW = shown_->width, bitmapH = shown_->height;
    // The bitmap may be a reduced decode: scale it up to full-resolution units, then by the zoom.
    const double scale = zoom_ * double(current_->info.longSide()) / std::max(bitmapW, bitmapH);
    const double ow = orientedWidth(), oh = orientedHeight();
    double cx = width / 2 + (ow / 2 - centerX_) * zoom_;
    double cy = height / 2 + (oh / 2 - centerY_) * zoom_;
    // Snap the image's corner to whole pixels so 100% is pixel-exact.
    const double left = cx - ow * zoom_ / 2, top = cy - oh * zoom_ / 2;
    cx += std::round(left) - left;
    cy += std::round(top) - top;

    D2D1_MATRIX_3X2_F m = matrix(1, 0, 0, 1, float(-bitmapW / 2), float(-bitmapH / 2));
    m = Editing::multiply(m, matrix(float(scale), 0, 0, float(scale)));
    m = Editing::multiply(m, orientation());
    return Editing::multiply(m, matrix(1, 0, 0, 1, float(cx), float(cy)));
}

// MARK: - Graphics

bool Viewer::initGraphics() {
    // The device started at launch; after a GPU reset, make a new one here.
    d3d_ = pendingDevice_.valid() ? pendingDevice_.get() : createDevice();
    if (!d3d_) return false;
    if (!d2dFactory_ && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                                                 reinterpret_cast<void**>(d2dFactory_.put())))) {
        return false;
    }
    auto dxgiDevice = d3d_.as<IDXGIDevice>();
    if (!dxgiDevice || FAILED(d2dFactory_->CreateDevice(dxgiDevice.get(), d2dDevice_.put())) ||
        FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, context_.put()))) {
        return false;
    }

    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    dxgiDevice->GetAdapter(adapter.put());
    if (!adapter || FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(factory.put())))) {
        return false;
    }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_NONE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    if (FAILED(factory->CreateSwapChainForHwnd(d3d_.get(), hwnd_, &desc, nullptr, nullptr, swapChain_.put()))) {
        return false;
    }
    factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);  // we do our own full screen
    createTarget();
    const D2D1_COLOR_F white{1, 1, 1, 0.9f};
    const D2D1_COLOR_F shade{0, 0, 0, 0.6f};
    const D2D1_COLOR_F dark{0, 0, 0, 0.9f};
    context_->CreateSolidColorBrush(&white, nullptr, brush_.put());
    context_->CreateSolidColorBrush(&shade, nullptr, overlayBrush_.put());
    context_->CreateSolidColorBrush(&dark, nullptr, darkBrush_.put());
    maxBitmapSize_ = context_->GetMaximumBitmapSize();
    trace("Direct2D ready");
    return true;
}

void Viewer::releaseGraphics() {
    gpuCache_.clear();
    gpuOrder_.clear();
    gpuBytes_ = 0;
    shown_.reset();
    brush_.reset();
    overlayBrush_.reset();
    darkBrush_.reset();
    colorEffect_.reset();
    gammaEffect_.reset();
    sharpenEffect_.reset();
    target_.reset();
    if (context_) context_->SetTarget(nullptr);
    swapChain_.reset();
    context_.reset();
    d2dDevice_.reset();
    d3d_.reset();
}

void Viewer::createTarget() {
    ComPtr<IDXGISurface> surface;
    if (FAILED(swapChain_->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put())))) return;
    D2D1_BITMAP_PROPERTIES1 properties{};
    properties.pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
    properties.dpiX = properties.dpiY = 96;  // work in device pixels
    properties.bitmapOptions = static_cast<D2D1_BITMAP_OPTIONS>(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW);
    context_->CreateBitmapFromDxgiSurface(surface.get(), &properties, target_.put());
    context_->SetTarget(target_.get());
    context_->SetDpi(96, 96);
}

void Viewer::resize() {
    if (!swapChain_) return;
    context_->SetTarget(nullptr);
    target_.reset();
    swapChain_->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
    createTarget();
}

std::shared_ptr<GpuImage> Viewer::upload(const Decoded& image) {
    auto gpu = std::make_shared<GpuImage>();
    gpu->width = image.width;
    gpu->height = image.height;
    gpu->bytes = image.bytes();
    const UINT longSide = image.longSide();
    const UINT tile = longSide <= maxBitmapSize_ ? longSide : std::min(maxBitmapSize_, 8192u);
    D2D1_BITMAP_PROPERTIES1 properties{};
    properties.pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
    properties.dpiX = properties.dpiY = 96;
    for (UINT y = 0; y < image.height; y += tile) {
        for (UINT x = 0; x < image.width; x += tile) {
            const UINT w = std::min(tile, image.width - x), h = std::min(tile, image.height - y);
            GpuImage::Tile t;
            const uint8_t* start = image.pixels.get() + size_t(y) * image.stride + size_t(x) * 4;
            if (FAILED(context_->CreateBitmap(D2D1_SIZE_U{w, h}, start, image.stride, &properties, t.bitmap.put()))) {
                return nullptr;
            }
            t.rect = D2D1_RECT_F{float(x), float(y), float(x + w), float(y + h)};
            gpu->tiles.push_back(std::move(t));
        }
    }
    return gpu;
}

std::shared_ptr<GpuImage> Viewer::gpuFor(const DecodeKey& key, const std::shared_ptr<Decoded>& image) {
    if (auto it = gpuCache_.find(key); it != gpuCache_.end()) return it->second;
    auto gpu = upload(*image);
    if (!gpu) return nullptr;
    gpuCache_[key] = gpu;
    gpuOrder_.push_back(key);
    gpuBytes_ += gpu->bytes;
    // Oldest first, never what's on screen.
    while (gpuBytes_ > kGpuBudget && gpuOrder_.size() > 1) {
        auto victim = std::find_if(gpuOrder_.begin(), gpuOrder_.end(),
                                   [&](const DecodeKey& k) { return !(k == currentKey_) && !(k == key); });
        if (victim == gpuOrder_.end()) break;
        gpuBytes_ -= gpuCache_[*victim]->bytes;
        gpuCache_.erase(*victim);
        gpuOrder_.erase(victim);
    }
    return gpu;
}

void Viewer::forgetGpu(const std::wstring& path) {
    for (auto it = gpuOrder_.begin(); it != gpuOrder_.end();) {
        if (samePath(it->path, path)) {
            gpuBytes_ -= gpuCache_[*it]->bytes;
            gpuCache_.erase(*it);
            it = gpuOrder_.erase(it);
        } else {
            ++it;
        }
    }
}

bool Viewer::applyEffects(ID2D1Image* input, ComPtr<ID2D1Image>& output) {
    if (adjustments_.isIdentity() || !context_) return false;
    ComPtr<ID2D1Image> image(input);
    if (adjustments_.needsColorMatrix()) {
        if (!colorEffect_) context_->CreateEffect(CLSID_D2D1ColorMatrix, colorEffect_.put());
        if (colorEffect_) {
            // Auto correction measures each picture once.
            const std::wstring identity = current_ ? current_->info.path + L"#" + std::to_wstring(current_->frame) : L"";
            if (adjustments_.autoCorrect && current_ && levelsFor_ != identity) {
                levels_ = measureLevels(*current_);
                levelsFor_ = identity;
            }
            colorEffect_->SetInput(0, image.get());
            colorEffect_->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, colorMatrix(adjustments_, levels_));
            colorEffect_->SetValue(D2D1_COLORMATRIX_PROP_CLAMP_OUTPUT, TRUE);
            colorEffect_->GetOutput(image.put());
        }
    }
    if (adjustments_.gamma != 0) {
        if (!gammaEffect_) context_->CreateEffect(CLSID_D2D1GammaTransfer, gammaEffect_.put());
        if (gammaEffect_) {
            const float exponent = std::pow(2.0f, -adjustments_.gamma);
            gammaEffect_->SetInput(0, image.get());
            gammaEffect_->SetValue(D2D1_GAMMATRANSFER_PROP_RED_EXPONENT, exponent);
            gammaEffect_->SetValue(D2D1_GAMMATRANSFER_PROP_GREEN_EXPONENT, exponent);
            gammaEffect_->SetValue(D2D1_GAMMATRANSFER_PROP_BLUE_EXPONENT, exponent);
            gammaEffect_->SetValue(D2D1_GAMMATRANSFER_PROP_ALPHA_DISABLE, TRUE);
            gammaEffect_->GetOutput(image.put());
        }
    }
#ifdef GLANCE_HAS_SHARPEN
    if (adjustments_.sharpen > 0) {
        if (!sharpenEffect_) context_->CreateEffect(CLSID_D2D1Sharpen, sharpenEffect_.put());
        if (sharpenEffect_) {
            sharpenEffect_->SetInput(0, image.get());
            sharpenEffect_->SetValue(D2D1_SHARPEN_PROP_SHARPNESS, adjustments_.sharpen * 5.0f);
            sharpenEffect_->SetValue(D2D1_SHARPEN_PROP_THRESHOLD, 0.0f);
            sharpenEffect_->GetOutput(image.put());
        }
    }
#endif
    output = image;
    return true;
}

void Viewer::drawImage(D2D1_INTERPOLATION_MODE mode) {
    for (const auto& tile : shown_->tiles) {
        ComPtr<ID2D1Image> adjusted;
        if (applyEffects(tile.bitmap.get(), adjusted)) {
            const D2D1_POINT_2F offset{tile.rect.left, tile.rect.top};
            context_->DrawImage(adjusted.get(), &offset, nullptr, mode, D2D1_COMPOSITE_MODE_SOURCE_OVER);
            // The effects are reused for the next tile, so this one must be drawn first.
            if (shown_->tiles.size() > 1) context_->Flush();
        } else {
            context_->DrawBitmap(tile.bitmap.get(), &tile.rect, 1.0f, mode, nullptr, nullptr);
        }
    }
}

std::wstring Viewer::overlayText() const {
    const std::wstring* path = navigator_.current();
    if (!path) return {};
    const std::wstring position = std::to_wstring(navigator_.index() + 1) + L" / " + std::to_wstring(navigator_.count());
    const bool ready = current_ && samePath(current_->info.path, *path);
    if (!showingFullInfo()) {
        return fileName(*path) + L"    " + position + (ready && current_->info.isPdf ? L"    " + current_->info.pdfPages : L"");
    }

    std::wstring text = fileName(*path) + L"\n" + position;
    if (!ready) return text;
    const ImageInfo& info = current_->info;
    wchar_t line[200];
    wchar_t size[32] = L"";
    StrFormatByteSizeW(static_cast<LONGLONG>(info.fileSize), size, static_cast<UINT>(std::size(size)));
    if (info.isPdf) {
        text += L"\n" + info.pdfPages + L"\n" + std::wstring(size) + L"  ·  PDF document";
    } else {
        swprintf(line, 200, L"\n%u × %u px  (%.1f MP)", info.orientedWidth(), info.orientedHeight(),
                 double(info.width) * info.height / 1e6);
        text += line;
        text += L"\n" + std::wstring(size) + (info.format.empty() ? L"" : L"  ·  " + info.format);
        if (!info.taken.empty()) text += L"\nTaken   " + info.taken;
        if (!info.camera.empty()) text += L"\nCamera  " + info.camera;
        if (!info.lens.empty()) text += L"\nLens    " + info.lens;
        if (!info.exposure.empty()) text += L"\n" + info.exposure;
    }
    swprintf(line, 200, L"\nZoom    %d%%", static_cast<int>(std::lround(zoom_ * 100)));
    text += line;
    if (edited_ || !adjustments_.isIdentity()) text += L"  ·  edited";
    return text;
}

bool Viewer::ensureText() {
    if (!dwrite_ && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                               reinterpret_cast<IUnknown**>(dwrite_.put())))) {
        return false;
    }
    const UINT dpi = GetDpiForWindow(hwnd_);
    if (!textFormat_ || textFormatDpi_ != dpi) {
        textFormat_.reset();
        // Monospaced so the info panel's labels line up.
        dwrite_->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, 13.0f * dpi / 96.0f, L"", textFormat_.put());
        textFormatDpi_ = dpi;
    }
    return static_cast<bool>(textFormat_);
}

void Viewer::drawBusyNote() {
    if (!ensureText()) return;
    const std::wstring text = showingPdf()
        ? L"Rendering screen " + std::to_wstring(frame_ + 1) + L" of " + std::to_wstring(pdfScreens_) + L"…   Space skips ahead"
        : std::wstring(L"Loading…");
    const float scale = GetDpiForWindow(hwnd_) / 96.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), textFormat_.get(), 800.0f * scale,
                                         100.0f * scale, layout.put()))) {
        return;
    }
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    double width, height;
    viewSize(width, height);
    const float padX = 14 * scale, padY = 8 * scale, left = 20 * scale;
    const float bottom = static_cast<float>(height) - 20 * scale;
    const float top = bottom - metrics.height - padY * 2;
    const D2D1_ROUNDED_RECT box{{left, top, left + metrics.width + padX * 2, bottom}, 8 * scale, 8 * scale};
    context_->FillRoundedRectangle(&box, overlayBrush_.get());
    context_->DrawTextLayout(D2D1_POINT_2F{left + padX, top + padY}, layout.get(), brush_.get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void Viewer::drawOverlay() {
    const std::wstring text = overlayText();
    if (text.empty() || !ensureText()) return;
    const float scale = GetDpiForWindow(hwnd_) / 96.0f;
    double width, height;
    viewSize(width, height);
    const float left = 20 * scale, top = 16 * scale, padX = 14 * scale, padY = 10 * scale;
    // Each line stays on one line: the box grows to fit it, and a name too long for the window
    // ends in an ellipsis rather than wrapping.
    const float maxWidth = std::max(static_cast<float>(width) - left * 2 - padX * 2, 40 * scale);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), textFormat_.get(), maxWidth,
                                         2000.0f * scale, layout.put()))) {
        return;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    ComPtr<IDWriteInlineObject> ellipsis;
    dwrite_->CreateEllipsisTrimmingSign(textFormat_.get(), ellipsis.put());
    layout->SetTrimming(&trimming, ellipsis.get());
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    const float textWidth = std::min(metrics.width, maxWidth);
    const D2D1_ROUNDED_RECT box{{left, top, left + textWidth + padX * 2, top + metrics.height + padY * 2}, 8 * scale, 8 * scale};
    overlayRect_ = box.rect;
    context_->FillRoundedRectangle(&box, overlayBrush_.get());
    context_->DrawTextLayout(D2D1_POINT_2F{left + padX, top + padY}, layout.get(), brush_.get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void Viewer::showNotice(const std::wstring& text) {
    notice_ = text;
    SetTimer(hwnd_, kNoticeTimer, kNoticeMs, nullptr);
    render();
}

void Viewer::drawNotice() {
    if (!ensureText()) return;
    const float scale = GetDpiForWindow(hwnd_) / 96.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(notice_.c_str(), static_cast<UINT32>(notice_.size()), textFormat_.get(), 800.0f * scale,
                                         100.0f * scale, layout.put()))) {
        return;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    double width, height;
    viewSize(width, height);
    // Top centre, or below the info box at the top left in a window too narrow for both.
    const float padX = 16 * scale, padY = 8 * scale;
    const float left = (static_cast<float>(width) - metrics.width) / 2 - padX;
    const float top = overlayRect_.bottom > 0 && left < overlayRect_.right + 8 * scale ? overlayRect_.bottom + 8 * scale : 16 * scale;
    const D2D1_ROUNDED_RECT box{{left, top, left + metrics.width + padX * 2, top + metrics.height + padY * 2}, 8 * scale, 8 * scale};
    context_->FillRoundedRectangle(&box, overlayBrush_.get());
    context_->DrawTextLayout(D2D1_POINT_2F{left + padX - metrics.left, top + padY}, layout.get(), brush_.get(),
                             D2D1_DRAW_TEXT_OPTIONS_NONE);
}

std::shared_ptr<GpuImage> Viewer::pdfCover(const std::wstring& path, const DecodeRequest& request, bool load) {
    const DecodeKey key = keyFor(path, 0, request);
    if (auto it = gpuCache_.find(key); it != gpuCache_.end()) return it->second;
    if (auto image = pipeline_->cached(key)) return gpuFor(key, image);
    if (load && std::find(coverKeys_.begin(), coverKeys_.end(), key) == coverKeys_.end()) {
        coverKeys_.push_back(key);  // asked for once; render() runs again when it's decoded
        pipeline_->load(key);
    }
    return nullptr;
}

void Viewer::drawGpuImage(const GpuImage& image, const D2D1_RECT_F& rect, float opacity) {
    const float sx = (rect.right - rect.left) / image.width, sy = (rect.bottom - rect.top) / image.height;
    const D2D1_MATRIX_3X2_F transform = matrix(sx, 0, 0, sy, rect.left, rect.top);
    context_->SetTransform(&transform);
    for (const auto& tile : image.tiles) {
        context_->DrawBitmap(tile.bitmap.get(), &tile.rect, opacity, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
    }
    const D2D1_MATRIX_3X2_F plain = identity();
    context_->SetTransform(&plain);
}

void Viewer::drawEndPage() {
    if (!ensureText()) return;
    const float scale = GetDpiForWindow(hwnd_) / 96.0f;
    double width, height;
    viewSize(width, height);
    const std::wstring* now = navigator_.current();
    const std::wstring* next = neighbourPdf(endPage_);
    // The cover you're heading to is decoded ahead like any neighbouring file. This PDF's own cover
    // usually isn't still cached by its last page: it's asked for at a small size, and appears when
    // it's ready.
    // The file you're heading to, large: a PDF's cover or the photo itself (a movie has none).
    // Usually decoded ahead already; if not, asked for small, and it appears when it's ready.
    const bool toVideo = next && isVideoFile(*next);
    std::shared_ptr<GpuImage> heading = next && !toVideo ? pdfCover(*next, openingRequest(), false) : nullptr;
    if (!heading && next && !toVideo) heading = pdfCover(*next, DecodeRequest{0, 0, 1024}, true);
    const bool fromVideo = now && isVideoFile(*now);
    std::shared_ptr<GpuImage> leaving = now && !fromVideo ? pdfCover(*now, openingRequest(), false) : nullptr;
    if (!leaving && now && !fromVideo) leaving = pdfCover(*now, DecodeRequest{0, 0, 1024}, true);
    const bool forward = endPage_ > 0;
    const bool toPdf = next && Pdf::isPdf(*next);
    const bool fromPdf = now && Pdf::isPdf(*now);
    std::wstring text = fromPdf ? (forward ? L"End of " : L"Start of ") + fileName(*now) : now ? fileName(*now) : std::wstring();
    if (next) {
        text += (forward ? L"\n\nNext: " : L"\n\nPrevious: ") + fileName(*next);
    } else {
        text += forward ? L"\n\nNothing after this one" : L"\n\nNothing before this one";
    }
    const std::wstring buttonText = forward ? (toPdf ? L"Next document  \u203A" : L"Next file  \u203A")
                                            : (toPdf ? L"\u2039  Previous document" : L"\u2039  Previous file");
    const std::wstring back = fromPdf ? (forward ? L"Backspace back to the last page" : L"Space back to the first page")
                                      : (forward ? L"Backspace back to " : L"Space back to ") + (now ? fileName(*now) : std::wstring());
    std::wstring keysText = (forward ? L"Ctrl+Page Down  \u00B7  " : L"Ctrl+Page Up  \u00B7  ") + back;
    if (!next) keysText = back;
    const float maxWidth = std::max(static_cast<float>(width) - 80 * scale, 100 * scale);
    auto makeLayout = [&](const std::wstring& t, ComPtr<IDWriteTextLayout>& out) {
        if (FAILED(dwrite_->CreateTextLayout(t.c_str(), static_cast<UINT32>(t.size()), textFormat_.get(), maxWidth,
                                             1000.0f * scale, out.put()))) {
            return false;
        }
        out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        return true;
    };
    ComPtr<IDWriteTextLayout> layout, buttonLayout, keysLayout;
    if (!makeLayout(text, layout) || !makeLayout(buttonText, buttonLayout) || !makeLayout(keysText, keysLayout)) return;
    DWRITE_TEXT_METRICS metrics{}, buttonMetrics{}, keysMetrics{};
    layout->GetMetrics(&metrics);
    buttonLayout->GetMetrics(&buttonMetrics);
    keysLayout->GetMetrics(&keysMetrics);
    const float buttonH = buttonMetrics.height + 24 * scale, buttonW = buttonMetrics.width + 48 * scale;
    const float below = 20 * scale + (next ? buttonH + 14 * scale : 0) + keysMetrics.height;

    // Both covers side by side in reading order (previous on the left, unless right to left), bottoms
    // lined up: the one Space or Backspace goes to is large, the one you're leaving half the size and
    // dimmed. A cover not decoded yet keeps its place (with the other's proportions), so nothing jumps.
    auto aspect = [](const std::shared_ptr<GpuImage>& image) {
        return image && image->width && image->height ? float(image->width) / float(image->height) : 0.0f;
    };
    const float bigAspect = aspect(heading) > 0 ? aspect(heading) : aspect(leaving) > 0 ? aspect(leaving) : 0.7f;
    const float smallAspect = aspect(leaving) > 0 ? aspect(leaving) : bigAspect;
    const float gap = 24 * scale, between = 32 * scale;
    float bigH = std::min(static_cast<float>(height) * 0.45f, 420 * scale);
    float bigW = bigH * bigAspect, smallH = bigH / 2, smallW = smallH * smallAspect;
    if (const float row = bigW + between + smallW; row > maxWidth) {
        const float shrink = maxWidth / row;
        bigH *= shrink;
        bigW *= shrink;
        smallH *= shrink;
        smallW *= shrink;
    }
    const bool showCovers = heading || leaving;
    const float total = (showCovers ? bigH + gap : 0) + metrics.height + below;
    float y = (static_cast<float>(height) - total) / 2;
    if (showCovers) {
        // Forward, this PDF comes first in reading order; going back, the previous one does.
        const bool smallFirst = forward != settings_.pdfRightToLeft;
        const float left = (static_cast<float>(width) - (bigW + between + smallW)) / 2;
        const float bottom = y + bigH;
        const float bigX = smallFirst ? left + smallW + between : left;
        const float smallX = smallFirst ? left : left + bigW + between;
        auto draw = [&](const std::shared_ptr<GpuImage>& image, float x, float w, float h, float opacity) {
            if (!image) return;
            const D2D1_RECT_F rect{x, bottom - h, x + w, bottom};
            drawGpuImage(*image, rect, opacity);
            const D2D1_RECT_F frame{rect.left - 0.5f, rect.top - 0.5f, rect.right + 0.5f, rect.bottom + 0.5f};
            context_->DrawRectangle(&frame, overlayBrush_.get(), 1.0f, nullptr);
        };
        draw(heading, bigX, bigW, bigH, 1.0f);
        draw(leaving, smallX, smallW, smallH, 0.5f);
        y += bigH + gap;
    }
    const float boxLeft = (static_cast<float>(width) - metrics.width) / 2 - 16 * scale;
    const D2D1_ROUNDED_RECT box{{boxLeft, y - 10 * scale, boxLeft + metrics.width + 32 * scale, y + metrics.height + 10 * scale},
                                8 * scale, 8 * scale};
    context_->FillRoundedRectangle(&box, overlayBrush_.get());
    context_->DrawTextLayout(D2D1_POINT_2F{(static_cast<float>(width) - maxWidth) / 2, y}, layout.get(), brush_.get(),
                             D2D1_DRAW_TEXT_OPTIONS_NONE);
    y += metrics.height + 20 * scale;
    endButton_ = {};
    if (next) {
        // The way on: a button, not another page turn.
        const float x = (static_cast<float>(width) - buttonW) / 2;
        endButton_ = {x, y, x + buttonW, y + buttonH};
        const D2D1_ROUNDED_RECT button{endButton_, 8 * scale, 8 * scale};
        context_->FillRoundedRectangle(&button, overlayBrush_.get());
        if (endButtonHover_) context_->FillRoundedRectangle(&button, overlayBrush_.get());
        context_->DrawRoundedRectangle(&button, brush_.get(), (endButtonHover_ ? 2.0f : 1.0f) * scale);
        context_->DrawTextLayout(D2D1_POINT_2F{(static_cast<float>(width) - maxWidth) / 2, y + 12 * scale}, buttonLayout.get(),
                                 brush_.get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
        y += buttonH + 14 * scale;
    }
    context_->DrawTextLayout(D2D1_POINT_2F{(static_cast<float>(width) - maxWidth) / 2, y}, keysLayout.get(), brush_.get(),
                             D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void Viewer::render() {
    if (!context_ || !target_) return;
    context_->BeginDraw();
    const D2D1_MATRIX_3X2_F plain = identity();
    const D2D1_COLOR_F background = colour(settings_.background);
    context_->SetTransform(&plain);
    context_->Clear(&background);
    overlayRect_ = {};  // set again if the info is drawn

    if (current_ && !shown_) shown_ = gpuFor(currentKey_, current_);
    if (endPage_) {
        drawEndPage();
    } else if (current_ && shown_) {
        const D2D1_MATRIX_3X2_F transform = imageTransform();
        context_->SetTransform(&transform);
        // Screen pixels per bitmap pixel decides the filter: smooth when shrinking, real pixels
        // when blown right up (if Settings asks for that).
        const double scale = std::sqrt(transform._11 * transform._11 + transform._12 * transform._12);
        const D2D1_INTERPOLATION_MODE mode = (scale >= 4 && settings_.pixelatedZoom) ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                                             : scale < 0.99 ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC
                                                            : D2D1_INTERPOLATION_MODE_LINEAR;
        drawImage(mode);
        context_->SetTransform(&plain);
    }
    if (dragging_ && zoomBox_ && didDrag_ && brush_) {
        D2D1_RECT_F box{float(std::min(dragStart_.x, dragLast_.x)) + 0.5f, float(std::min(dragStart_.y, dragLast_.y)) + 0.5f,
                        float(std::max(dragStart_.x, dragLast_.x)) + 0.5f, float(std::max(dragStart_.y, dragLast_.y)) + 0.5f};
        context_->DrawRectangle(&box, brush_.get(), 1.0f, nullptr);
    }
    if (hasSelection_ && !endPage_ && brush_ && darkBrush_) {
        // Crop selection: a light line over a dark one, visible on any picture.
        const D2D1_POINT_2F a = toView(selection_.left, selection_.top), b = toView(selection_.right, selection_.bottom);
        const D2D1_RECT_F box{std::round(a.x) + 0.5f, std::round(a.y) + 0.5f, std::round(b.x) - 0.5f, std::round(b.y) - 0.5f};
        context_->DrawRectangle(&box, darkBrush_.get(), 3.0f, nullptr);
        context_->DrawRectangle(&box, brush_.get(), 1.0f, nullptr);
    }
    if (showingFullInfo() || settings_.showFilename) drawOverlay();
    if (busy_ && waiting_) drawBusyNote();
    if (barVisible_ && settings_.showControls && current_) drawControlBar();
    if (!notice_.empty()) drawNotice();

    HRESULT hr = context_->EndDraw();
    if (SUCCEEDED(hr)) hr = swapChain_->Present(1, 0);
    static bool firstImagePresented = false;
    if (!firstImagePresented && shown_) {
        firstImagePresented = true;
        trace("first image presented");
    }
    // Each new picture or page as it reaches the screen (for timing page turns).
    static const GpuImage* lastPresented = nullptr;
    if (shown_ && shown_.get() != lastPresented) {
        lastPresented = shown_.get();
        trace("image presented");
    }
    if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        // GPU reset or driver update: rebuild everything and draw again.
        releaseGraphics();
        if (initGraphics()) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}
