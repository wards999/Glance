#include "ParameterStore.h"

#include "Common.h"
#include "Settings.h"

#include <shlobj.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <map>
#include <mutex>
#include <vector>

namespace ParameterStore {

namespace {

constexpr wchar_t kSection[] = L"Parameters";

std::wstring file(bool, const wchar_t* name = L"Parameters.ini") { return dataFile(name); }

/// INI keys can't contain '=' (or start with ';' or '['), which file names can.
std::wstring keyFor(const std::wstring& path) {
    std::wstring key;
    for (wchar_t c : lowercase(path)) {
        if (c == L'=') key += L"%3D";
        else if (c == L'%') key += L"%25";
        else key += c;
    }
    return key;
}

}  // namespace

std::wstring placesFile(bool createFolder) { return file(createFolder, L"Pages.ini"); }
std::wstring placesKey(const std::wstring& path) { return keyFor(path); }

std::optional<Adjustments> load(const std::wstring& path) {
    const std::wstring ini = file(false);
    if (ini.empty()) return std::nullopt;
    wchar_t value[256] = L"";
    if (!GetPrivateProfileStringW(kSection, keyFor(path).c_str(), L"", value, 256, ini.c_str())) return std::nullopt;
    Adjustments a;
    int autoCorrect = 0;
    if (swscanf_s(value, L"%f %f %f %f %f %f %f %f %d", &a.brightness, &a.contrast, &a.saturation, &a.gamma, &a.sharpen,
                  &a.cyanRed, &a.magentaGreen, &a.yellowBlue, &autoCorrect) != 9) {
        return std::nullopt;
    }
    a.autoCorrect = autoCorrect != 0;
    return a;
}

void save(const std::wstring& path, const Adjustments& a) {
    const std::wstring ini = file(true);
    if (ini.empty()) return;
    wchar_t value[256];
    swprintf(value, 256, L"%.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %d", a.brightness, a.contrast, a.saturation, a.gamma,
             a.sharpen, a.cyanRed, a.magentaGreen, a.yellowBlue, a.autoCorrect ? 1 : 0);
    WritePrivateProfileStringW(kSection, keyFor(path).c_str(), value, ini.c_str());
}

void clear(const std::wstring& path) {
    const std::wstring ini = file(false);
    if (!ini.empty()) WritePrivateProfileStringW(kSection, keyFor(path).c_str(), nullptr, ini.c_str());
}

}  // namespace ParameterStore

namespace PdfPlaces {

constexpr wchar_t kSection[] = L"Pages";
constexpr uint64_t kChunk = 64 * 1024;

namespace {

/// FNV-1a, 64-bit: fast, and plenty to tell PDFs apart (it isn't for security).
struct Fnv {
    uint64_t h = 0xcbf29ce484222325ull;
    void add(const uint8_t* data, size_t size) {
        for (size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 0x100000001b3ull;
    }
};

struct Known {
    ULONGLONG size;
    FILETIME written;
    std::wstring key;
};
std::mutex g_knownLock;
std::map<std::wstring, Known> g_known;  // by lowercased path: worked out this session

bool readAt(HANDLE file, uint64_t offset, uint8_t* buffer, DWORD size) {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD read = 0;
    return ReadFile(file, buffer, size, &read, &at) && read == size;
}

}  // namespace

std::wstring contentKey(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) return {};
    const ULONGLONG size = (ULONGLONG(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
    const std::wstring id = lowercase(path);
    {
        std::lock_guard lock(g_knownLock);
        auto it = g_known.find(id);
        if (it != g_known.end() && it->second.size == size &&
            CompareFileTime(&it->second.written, &attributes.ftLastWriteTime) == 0) {
            return it->second.key;
        }
    }
    const double start = nowMs();
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    // The size, then the first 64 KB and the last 64 KB (the whole file, once, if it's smaller).
    std::vector<uint8_t> buffer(static_cast<size_t>(std::min<uint64_t>(size, 2 * kChunk)));
    Fnv hash;
    uint8_t sizeBytes[8];
    for (int i = 0; i < 8; ++i) sizeBytes[i] = static_cast<uint8_t>(size >> (8 * i));
    hash.add(sizeBytes, 8);
    bool ok;
    if (size <= 2 * kChunk) {
        ok = readAt(file, 0, buffer.data(), static_cast<DWORD>(size));
        if (ok) hash.add(buffer.data(), static_cast<size_t>(size));
    } else {
        ok = readAt(file, 0, buffer.data(), static_cast<DWORD>(kChunk)) &&
             readAt(file, size - kChunk, buffer.data() + kChunk, static_cast<DWORD>(kChunk));
        if (ok) hash.add(buffer.data(), static_cast<size_t>(2 * kChunk));
    }
    CloseHandle(file);
    if (!ok) return {};
    wchar_t key[48];
    swprintf(key, 48, L"h%llx-%016llx", size, static_cast<unsigned long long>(hash.h));
    {
        std::lock_guard lock(g_knownLock);
        g_known[id] = Known{size, attributes.ftLastWriteTime, key};
    }
    char line[96];
    snprintf(line, sizeof(line), "PDF place key worked out in %.2f ms", nowMs() - start);
    trace(line);
    return key;
}

std::optional<Place> load(const std::wstring& path) {
    const std::wstring ini = ParameterStore::placesFile(false);
    if (ini.empty()) return std::nullopt;
    const std::wstring key = contentKey(path);
    if (key.empty()) return std::nullopt;
    wchar_t value[128] = L"";
    if (!GetPrivateProfileStringW(kSection, key.c_str(), L"", value, 128, ini.c_str())) {
        // Saved by an older Glance under the file's path: move it to the contents' key.
        const std::wstring old = ParameterStore::placesKey(path);
        if (!GetPrivateProfileStringW(kSection, old.c_str(), L"", value, 128, ini.c_str())) return std::nullopt;
        WritePrivateProfileStringW(kSection, key.c_str(), value, ini.c_str());
        WritePrivateProfileStringW(kSection, old.c_str(), nullptr, ini.c_str());
    }
    Place place;
    // An older Glance wrote only the first three; the zoom is then fitted.
    const int fields = swscanf_s(value, L"%d %d %d %lf %lf %lf", &place.page, &place.screen, &place.layout, &place.zoom,
                                 &place.centerX, &place.centerY);
    if (fields < 3 || place.page < 1 || place.screen < 0) return std::nullopt;
    if (fields < 6 || place.zoom < 0) place = Place{place.page, place.screen, place.layout};
    return place;
}

void save(const std::wstring& path, const Place& place) {
    const bool keep = place.page > 1 || place.zoom > 0;
    const std::wstring ini = ParameterStore::placesFile(keep);
    if (ini.empty()) return;
    wchar_t value[128];
    if (place.zoom > 0) {
        swprintf(value, 128, L"%d %d %d %.4f %.4f %.4f", place.page, place.screen, place.layout, place.zoom, place.centerX,
                 place.centerY);
    } else {
        swprintf(value, 128, L"%d %d %d", place.page, place.screen, place.layout);
    }
    // An entry an older Glance saved under the path goes either way: this one replaces it.
    WritePrivateProfileStringW(kSection, ParameterStore::placesKey(path).c_str(), nullptr, ini.c_str());
    const std::wstring key = contentKey(path);
    if (!key.empty()) WritePrivateProfileStringW(kSection, key.c_str(), keep ? value : nullptr, ini.c_str());
}

}  // namespace PdfPlaces
