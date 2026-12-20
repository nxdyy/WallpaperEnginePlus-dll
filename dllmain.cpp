#include "pch.h"
#include "zip_writer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <set>
#include <string>
#include <vector>

#include <shellapi.h>
#include <winver.h>

#include "MinHook.h"

namespace fs = std::filesystem;

namespace
{
    using HandlerFn = __int64(__fastcall*)(__int64 self, void* method, void* args);
    using QueuePushFn = __int64(__fastcall*)(void* queue, void* task);
    using AssignFn = void* (__fastcall*)(void* str, const char* data, size_t length);
    using KickFn = void  (__fastcall*)(void* self, char visible);

    // ---------------------------------------------------------------- 版本适配
    // 优先读取 DLL 同目录的 adaptation.json；缺失或版本未知时使用内置的
    // 2.9.0.23 默认值，并继续注入（仅提示，不阻止）。
    constexpr uintptr_t kDefaultHandlerRva = 0x270A0;        // OnBrowseWallpaperObjectMethodCall
    constexpr uintptr_t kDefaultQueuePushRva = 0x499F0;      // 任务队列 push
    constexpr uintptr_t kDefaultAssignRva = 0x52400;         // std::string::assign
    constexpr uintptr_t kDefaultKickRva = 0x3F760;           // 唤醒上传 worker
    constexpr uintptr_t kDefaultUiHostGlobalRva = 0x8382198; // 全局 UI 宿主
    constexpr char kDefaultLatestVersion[] = "2.9.0.74";
    constexpr size_t kMaxTaskPathLength = 32768;

    struct Adaptation
    {
        std::wstring moduleName = L"wallpaperui.dll"; // 锚点所在模块（2.9+ 在 DLL，旧版在 exe）
        uintptr_t handlerRva = kDefaultHandlerRva;
        uintptr_t queuePushRva = kDefaultQueuePushRva;
        uintptr_t assignRva = kDefaultAssignRva;
        uintptr_t kickRva = kDefaultKickRva;
        uintptr_t requestQueueOffset = 4512; // 待转码队列（0x11A0）
        uintptr_t uploadQueueOffset = 4552;  // 直接上传队列（0x11C8）
        uintptr_t taskSourceOffset = 96;     // std::wstring 源文件（网页 index.html / 场景 scene.pkg）
        uintptr_t taskTitleOffset = 128;     // std::string 标题
        uintptr_t taskFileOffset = 160;      // std::string 文件路径
        uintptr_t uiHostGlobalRva = kDefaultUiHostGlobalRva;
        uintptr_t uiHostBrowserOffset = 456; // 浏览器对象（2.9: host+456）
        uintptr_t uiHostWindowOffset = 464;  // 2.9: host+464 主窗口 HWND（0 表示枚举查找）
        uintptr_t uiHostClosingOffset = 0;   // 0 表示用 IsWindow 判断
        uintptr_t executeScriptSlot = 96;    // 浏览器对象虚表槽（2.9.0.72: index 12）
        uintptr_t executeScriptRva = 0x2FE080; // ExecuteJavaScriptAsync 函数入口
    };

    Adaptation g_adapt;
    std::string g_runningVersion;      // 当前 UI 模块版本，如 2.9.0.23
    std::string g_latestVersion;       // adaptation.json 中的 latest
    bool g_adaptationLoaded = false;   // 是否成功从文件读取到可用适配表
    bool g_adaptationVersionMatched = false; // 是否命中当前版本的专属表

    HandlerFn g_originalHandler = nullptr;
    QueuePushFn g_originalQueuePush = nullptr;
    AssignFn g_assignString = nullptr;
    KickFn g_kickWorker = nullptr;

    using CopyFileExWFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, LPPROGRESS_ROUTINE, LPVOID, LPBOOL, DWORD);
    using CopyFileWFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, BOOL);
    using MoveFileExWFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, DWORD);
    CopyFileExWFn g_originalCopyFileExW = nullptr;
    CopyFileWFn g_originalCopyFileW = nullptr;
    MoveFileExWFn g_originalMoveFileExW = nullptr;

    std::atomic<void*> g_self{ nullptr };
    std::atomic<HWND> g_mainWindow{ nullptr };
    // handler 与队列 push 在同一 UI 线程同步调用，用它区分“导出 mpkg”和“发送至移动设备”
    thread_local std::string g_currentMethod;
    std::wstring g_logPath;

    // 游戏内任务对象里的 MSVC std::string 布局：
    // +0 内联缓冲区 / 堆指针，+16 size，+24 capacity
    struct MsString
    {
        char buffer[16];
        size_t size;
        size_t capacity;
    };

    void Log(const std::wstring& text)
    {
        if (g_logPath.empty())
        {
            return;
        }

        std::wofstream out(g_logPath, std::ios::app);
        if (out)
        {
            out << text << L'\n';
        }
    }

    std::wstring HexValue(uintptr_t value)
    {
        wchar_t buffer[32] = {};
        swprintf_s(buffer, L"0x%llX",
                   static_cast<unsigned long long>(value));
        return buffer;
    }

    fs::path GetInstallDir()
    {
        wchar_t path[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (length == 0 || length >= MAX_PATH)
        {
            return {};
        }

        // ...\wallpaper_engine\bin\wallpaperui.exe -> ...\wallpaper_engine
        return fs::path(path).parent_path().parent_path();
    }

    // ---------------------------------------------------------------- 适配文件

    std::wstring AsciiToWide(const std::string& text)
    {
        return std::wstring(text.begin(), text.end());
    }

    std::string FormatVersion(DWORD ms, DWORD ls)
    {
        return std::to_string(HIWORD(ms)) + "." + std::to_string(LOWORD(ms)) + "." +
               std::to_string(HIWORD(ls)) + "." + std::to_string(LOWORD(ls));
    }

    std::string GetRunningFileVersion(const wchar_t* path)
    {
        DWORD dummy = 0;
        const DWORD size = GetFileVersionInfoSizeW(path, &dummy);
        if (size == 0)
        {
            return {};
        }

        std::vector<BYTE> data(size);
        if (!GetFileVersionInfoW(path, 0, size, data.data()))
        {
            return {};
        }

        VS_FIXEDFILEINFO* info = nullptr;
        UINT length = 0;
        if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info),
                            &length) ||
            info == nullptr)
        {
            return {};
        }

        return FormatVersion(info->dwFileVersionMS, info->dwFileVersionLS);
    }

    /** 2.9+ 的 UI 逻辑在 wallpaperui.dll；旧版在 wallpaperui.exe。 */
    std::string DetectRunningVersion()
    {
        wchar_t path[MAX_PATH] = {};
        HMODULE uiDll = GetModuleHandleW(L"wallpaperui.dll");
        if (uiDll == nullptr)
        {
            const fs::path dllPath = GetInstallDir() / L"bin" / L"wallpaperui.dll";
            if (fs::exists(dllPath))
            {
                for (int i = 0; i < 100 && uiDll == nullptr; ++i)
                {
                    Sleep(100);
                    uiDll = GetModuleHandleW(L"wallpaperui.dll");
                }
            }
        }

        if (uiDll != nullptr && GetModuleFileNameW(uiDll, path, MAX_PATH) > 0)
        {
            std::string version = GetRunningFileVersion(path);
            if (!version.empty())
            {
                return version;
            }
        }

        if (GetModuleFileNameW(nullptr, path, MAX_PATH) > 0)
        {
            return GetRunningFileVersion(path);
        }
        return {};
    }

    /** 取本 DLL 所在目录（不是被注入进程的 exe 目录）。 */
    fs::path GetSelfDirectory()    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&GetSelfDirectory), &module) ||
            module == nullptr)
        {
            return {};
        }

        wchar_t path[MAX_PATH] = {};
        if (GetModuleFileNameW(module, path, MAX_PATH) == 0)
        {
            return {};
        }
        return fs::path(path).parent_path();
    }

    size_t FindJsonKey(const std::string& json, size_t start, const char* key)
    {
        const std::string needle = std::string("\"") + key + "\"";
        return json.find(needle, start);
    }

    size_t SkipJsonSpace(const std::string& json, size_t pos)
    {
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' ||
                                     json[pos] == '\r' || json[pos] == '\n'))
        {
            ++pos;
        }
        return pos;
    }

    bool ReadJsonStringAt(const std::string& json, size_t keyPos, std::string& out)
    {
        const size_t colon = json.find(':', keyPos);
        if (colon == std::string::npos)
        {
            return false;
        }

        const size_t begin = SkipJsonSpace(json, colon + 1);
        if (begin >= json.size() || json[begin] != '"')
        {
            return false;
        }

        const size_t end = json.find('"', begin + 1);
        if (end == std::string::npos)
        {
            return false;
        }

        out.assign(json, begin + 1, end - begin - 1);
        return true;
    }

    bool ReadJsonUIntAt(const std::string& json, size_t keyPos, uintptr_t& out)
    {
        const size_t colon = json.find(':', keyPos);
        if (colon == std::string::npos)
        {
            return false;
        }

        size_t pos = SkipJsonSpace(json, colon + 1);
        std::string token;
        if (pos < json.size() && json[pos] == '"')
        {
            const size_t end = json.find('"', pos + 1);
            if (end == std::string::npos)
            {
                return false;
            }
            token.assign(json, pos + 1, end - pos - 1);
        }
        else
        {
            const size_t begin = pos;
            while (pos < json.size() &&
                   (std::isxdigit(static_cast<unsigned char>(json[pos])) ||
                    json[pos] == 'x' || json[pos] == 'X'))
            {
                ++pos;
            }
            token.assign(json, begin, pos - begin);
        }

        if (token.empty())
        {
            return false;
        }

        char* end = nullptr;
        const unsigned long long value = std::strtoull(token.c_str(), &end, 0);
        if (end == token.c_str())
        {
            return false;
        }

        out = static_cast<uintptr_t>(value);
        return true;
    }

    /** 从 keyPos 之后找第一个 JSON 对象，按花括号配对返回完整对象文本。 */
    bool ExtractJsonObject(const std::string& json, size_t keyPos, std::string& object)
    {
        const size_t open = json.find('{', keyPos);
        if (open == std::string::npos)
        {
            return false;
        }

        int depth = 0;
        bool inString = false;
        for (size_t i = open; i < json.size(); ++i)
        {
            const char c = json[i];
            if (inString)
            {
                if (c == '\\')
                {
                    ++i;
                }
                else if (c == '"')
                {
                    inString = false;
                }
                continue;
            }

            if (c == '"')
            {
                inString = true;
            }
            else if (c == '{')
            {
                ++depth;
            }
            else if (c == '}')
            {
                --depth;
                if (depth == 0)
                {
                    object.assign(json, open, i - open + 1);
                    return true;
                }
            }
        }
        return false;
    }

    bool FindVersionObject(const std::string& json, const std::string& version,
                           std::string& object)
    {
        if (version.empty())
        {
            return false;
        }

        const size_t versionsKey = FindJsonKey(json, 0, "versions");
        if (versionsKey == std::string::npos)
        {
            return false;
        }

        const size_t key = FindJsonKey(json, versionsKey, version.c_str());
        if (key == std::string::npos)
        {
            return false;
        }

        return ExtractJsonObject(json, key, object);
    }

    void ApplyAdaptationValue(const std::string& block, const char* key,
                              uintptr_t& target)
    {
        const size_t pos = FindJsonKey(block, 0, key);
        if (pos == std::string::npos)
        {
            return;
        }

        uintptr_t value = 0;
        if (ReadJsonUIntAt(block, pos, value))
        {
            target = value;
        }
    }

    void ApplyAdaptationString(const std::string& block, const char* key,
                               std::wstring& target)
    {
        const size_t pos = FindJsonKey(block, 0, key);
        if (pos == std::string::npos)
        {
            return;
        }

        std::string value;
        if (ReadJsonStringAt(block, pos, value) && !value.empty())
        {
            target = AsciiToWide(value);
        }
    }

    void ParseAdaptationBlock(const std::string& block, Adaptation& adapt)
    {
        ApplyAdaptationString(block, "module", adapt.moduleName);
        ApplyAdaptationValue(block, "handlerRva", adapt.handlerRva);
        ApplyAdaptationValue(block, "queuePushRva", adapt.queuePushRva);
        ApplyAdaptationValue(block, "assignRva", adapt.assignRva);
        ApplyAdaptationValue(block, "kickRva", adapt.kickRva);
        ApplyAdaptationValue(block, "requestQueueOffset", adapt.requestQueueOffset);
        ApplyAdaptationValue(block, "uploadQueueOffset", adapt.uploadQueueOffset);
        ApplyAdaptationValue(block, "taskSourceOffset", adapt.taskSourceOffset);
        ApplyAdaptationValue(block, "taskTitleOffset", adapt.taskTitleOffset);
        ApplyAdaptationValue(block, "taskFileOffset", adapt.taskFileOffset);
        ApplyAdaptationValue(block, "uiHostGlobalRva", adapt.uiHostGlobalRva);
        ApplyAdaptationValue(block, "uiHostBrowserOffset", adapt.uiHostBrowserOffset);
        ApplyAdaptationValue(block, "uiHostWindowOffset", adapt.uiHostWindowOffset);
        ApplyAdaptationValue(block, "uiHostClosingOffset", adapt.uiHostClosingOffset);
        ApplyAdaptationValue(block, "executeScriptSlot", adapt.executeScriptSlot);
        ApplyAdaptationValue(block, "executeScriptRva", adapt.executeScriptRva);
    }

    bool ReadAdaptationJson(std::string& text)
    {
        const fs::path dir = GetSelfDirectory();
        if (dir.empty())
        {
            return false;
        }

        std::ifstream in(dir / L"adaptation.json", std::ios::binary);
        if (!in)
        {
            return false;
        }

        text.assign(std::istreambuf_iterator<char>(in),
                    std::istreambuf_iterator<char>());
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF)
        {
            text.erase(0, 3);
        }
        return !text.empty();
    }

    void LogAdaptation()
    {
        Log(L"adaptation: version=" +
            AsciiToWide(g_runningVersion.empty() ? "unknown" : g_runningVersion) +
            L" latest=" + AsciiToWide(g_latestVersion) +
            L" source=" + (g_adaptationLoaded
                               ? (g_adaptationVersionMatched ? L"exact" : L"latest-table")
                               : L"builtin") +
            L" handler=0x" + [](uintptr_t v)
        {
            wchar_t buffer[32] = {};
            swprintf_s(buffer, L"%llX", static_cast<unsigned long long>(v));
            return std::wstring(buffer);
        }(g_adapt.handlerRva));
    }

    void LoadAdaptation()
    {
        Adaptation adapt;
        std::string json;
        if (ReadAdaptationJson(json))
        {
            const size_t latestKey = FindJsonKey(json, 0, "latest");
            if (latestKey != std::string::npos)
            {
                ReadJsonStringAt(json, latestKey, g_latestVersion);
            }

            std::string block;
            g_adaptationVersionMatched = FindVersionObject(json, g_runningVersion, block);
            if (!g_adaptationVersionMatched && !g_latestVersion.empty())
            {
                // 没有当前版本的专属表时，回退到 latest 表（正常注入）
                std::string latestBlock;
                if (FindVersionObject(json, g_latestVersion, latestBlock))
                {
                    block.swap(latestBlock);
                    Log(L"adaptation: no table for " + AsciiToWide(g_runningVersion) +
                        L", fallback to latest table " + AsciiToWide(g_latestVersion));
                }
            }

            if (!block.empty())
            {
                ParseAdaptationBlock(block, adapt);
                g_adaptationLoaded = true;
            }
            else
            {
                Log(L"adaptation: no usable table in adaptation.json, use built-in defaults");
            }
        }
        else
        {
            Log(L"adaptation: adaptation.json not found beside DLL, use built-in defaults");
        }

        g_adapt = adapt;
        if (g_latestVersion.empty())
        {
            g_latestVersion = kDefaultLatestVersion;
        }
        LogAdaptation();
    }

    void ShowVersionWarning()
    {
        std::wstring message =
            L"当前 Wallpaper Engine 版本：" +
            AsciiToWide(g_runningVersion.empty() ? "未知" : g_runningVersion) +
            L"\n最新适配版本：" + AsciiToWide(g_latestVersion) +
            L"\n\n将继续正常注入，但部分功能可能异常。\n请关注 WallpaperEnginePlus 的适配更新。";
        if (!g_adaptationLoaded)
        {
            message += L"\n\n未找到可用的 adaptation.json，已使用 DLL 内置配置。";
        }

        MessageBoxW(nullptr, message.c_str(), L"WallpaperEnginePlus 版本提示",
                    MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    }

    std::wstring Utf8ToWide(const char* text, size_t length)
    {
        if (text == nullptr || length == 0 || length > INT_MAX)
        {
            return {};
        }

        const int wideLength = MultiByteToWideChar(
            CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0);
        if (wideLength <= 0)
        {
            return {};
        }

        std::wstring result(static_cast<size_t>(wideLength), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(length),
                            result.data(), wideLength);
        return result;
    }

    std::string WideToUtf8(const std::wstring& text)
    {
        if (text.empty() || text.size() > static_cast<size_t>(INT_MAX))
        {
            return {};
        }

        const int size = WideCharToMultiByte(
            CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
            nullptr, 0, nullptr, nullptr);
        if (size <= 0)
        {
            return {};
        }

        std::string result(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                            result.data(), size, nullptr, nullptr);
        return result;
    }

    fs::path PathFromGameString(const char* text, size_t length)
    {
        if (text == nullptr || length == 0 || length > INT_MAX)
        {
            return {};
        }

        int wideLength = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, text, static_cast<int>(length), nullptr, 0);
        if (wideLength > 0)
        {
            std::wstring result(static_cast<size_t>(wideLength), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text, static_cast<int>(length),
                                result.data(), wideLength);
            return fs::path(result);
        }

        // 极少数旧壁纸路径是 ANSI，退回到系统代码页
        wideLength = MultiByteToWideChar(
            CP_ACP, 0, text, static_cast<int>(length), nullptr, 0);
        if (wideLength > 0)
        {
            std::wstring result(static_cast<size_t>(wideLength), L'\0');
            MultiByteToWideChar(CP_ACP, 0, text, static_cast<int>(length),
                                result.data(), wideLength);
            return fs::path(result);
        }

        return {};
    }

    char* GetMsStringData(MsString* value)
    {
        if (value == nullptr)
        {
            return nullptr;
        }

        if (value->capacity <= 15)
        {
            return value->buffer;
        }

        char* pointer = nullptr;
        std::memcpy(&pointer, value->buffer, sizeof(pointer));
        return pointer;
    }

    bool EndsWithInsensitive(const char* text, size_t length, const char* suffix)
    {
        const size_t suffixLength = std::strlen(suffix);
        if (text == nullptr || length < suffixLength)
        {
            return false;
        }

        for (size_t i = 0; i < suffixLength; ++i)
        {
            char left = text[length - suffixLength + i];
            char right = suffix[i];
            if (left >= 'A' && left <= 'Z')
            {
                left = static_cast<char>(left - 'A' + 'a');
            }
            if (right >= 'A' && right <= 'Z')
            {
                right = static_cast<char>(right - 'A' + 'a');
            }
            if (left != right)
            {
                return false;
            }
        }

        return true;
    }

    bool BuildWebZip(const fs::path& entryPath, std::string& zipPathUtf8)
    {
        try
        {
            const fs::path wallpaperDir = entryPath.parent_path();
            if (wallpaperDir.empty() || !fs::is_directory(wallpaperDir))
            {
                Log(L"web: wallpaper directory not found");
                return false;
            }

            if (!fs::is_regular_file(wallpaperDir / L"project.json"))
            {
                Log(L"web: project.json missing");
                return false;
            }

            std::wstring baseName = wallpaperDir.filename().wstring();
            const bool asciiName = std::all_of(
                baseName.begin(), baseName.end(),
                [](wchar_t c) { return c < 128; });
            if (!asciiName || baseName.empty())
            {
                baseName = L"web_" + std::to_wstring(GetTickCount64());
            }

            const fs::path outputPath =
                GetInstallDir() / L"projects" / L"temp" / L"mobile" / L"web" /
                (baseName + L".zip");

            std::error_code ec;
            fs::create_directories(outputPath.parent_path(), ec);
            if (ec)
            {
                Log(L"web: create output directory failed");
                return false;
            }

            ZipWriter writer;
            if (!writer.Open(outputPath))
            {
                Log(L"web: open zip failed");
                return false;
            }

            bool hasProjectJson = false;
            for (const auto& item : fs::recursive_directory_iterator(
                     wallpaperDir, fs::directory_options::skip_permission_denied))
            {
                if (!item.is_regular_file())
                {
                    continue;
                }

                const fs::path relativePath = fs::relative(item.path(), wallpaperDir);
                const auto utf8Name = relativePath.generic_u8string();
                const std::string archiveName(
                    reinterpret_cast<const char*>(utf8Name.c_str()),
                    utf8Name.size());

                if (archiveName.empty())
                {
                    continue;
                }
                if (archiveName == "project.json")
                {
                    hasProjectJson = true;
                }

                if (!writer.AddFile(item.path(), archiveName))
                {
                    writer.Close();
                    fs::remove(outputPath, ec);
                    Log(L"web: add zip entry failed");
                    return false;
                }
            }

            if (!hasProjectJson || !writer.Close())
            {
                fs::remove(outputPath, ec);
                Log(L"web: finalize zip failed");
                return false;
            }

            zipPathUtf8 = WideToUtf8(outputPath.wstring());
            return !zipPathUtf8.empty();
        }
        catch (...)
        {
            Log(L"web: zip exception");
            return false;
        }
    }

    bool BuildWebZip(const char* entryUtf8, size_t entryLength, std::string& zipPathUtf8)
    {
        return BuildWebZip(PathFromGameString(entryUtf8, entryLength), zipPathUtf8);
    }

    bool EndsWithInsensitiveWide(const wchar_t* text, size_t length, const wchar_t* suffix)
    {
        const size_t suffixLength = wcslen(suffix);
        if (text == nullptr || length < suffixLength)
        {
            return false;
        }

        for (size_t i = 0; i < suffixLength; ++i)
        {
            wchar_t left = text[length - suffixLength + i];
            wchar_t right = suffix[i];
            if (left >= L'A' && left <= L'Z')
            {
                left = static_cast<wchar_t>(left - L'A' + L'a');
            }
            if (right >= L'A' && right <= L'Z')
            {
                right = static_cast<wchar_t>(right - L'A' + L'a');
            }
            if (left != right)
            {
                return false;
            }
        }

        return true;
    }

    /**
     * 在任务对象前 304 字节内查找以 .html/.htm 结尾的入口路径。
     * 字段可能是窄字符串，也可能是宽字符串（std::wstring 布局相同，
     * 但 size 是 wchar 数量），所以两种解释都尝试。
     */
    bool FindWebEntry(void* task, fs::path& entryPath)
    {
        for (uintptr_t offset = 0; offset + sizeof(MsString) <= 304; offset += 8)
        {
            auto* value = reinterpret_cast<MsString*>(static_cast<char*>(task) + offset);
            if (value->size < 5 || value->size >= 1024)
            {
                continue;
            }

            char* data = GetMsStringData(value);
            if (data != nullptr && !IsBadReadPtr(data, value->size))
            {
                bool printable = true;
                for (size_t i = 0; i < value->size; ++i)
                {
                    const unsigned char c = static_cast<unsigned char>(data[i]);
                    if (c < 0x20 || c == 0x7F)
                    {
                        printable = false;
                        break;
                    }
                }

                if (printable &&
                    (EndsWithInsensitive(data, value->size, ".html") ||
                     EndsWithInsensitive(data, value->size, ".htm")))
                {
                    entryPath = PathFromGameString(data, value->size);
                    Log(L"web entry (narrow) at task+" + std::to_wstring(offset) +
                        L" = " + Utf8ToWide(data, value->size));
                    return true;
                }
            }

            auto* wideData = reinterpret_cast<wchar_t*>(data);
            if (wideData != nullptr &&
                !IsBadReadPtr(wideData, value->size * sizeof(wchar_t)))
            {
                bool printable = true;
                for (size_t i = 0; i < value->size; ++i)
                {
                    if (wideData[i] < 0x20 || wideData[i] == 0x7F)
                    {
                        printable = false;
                        break;
                    }
                }

                if (printable &&
                    (EndsWithInsensitiveWide(wideData, value->size, L".html") ||
                     EndsWithInsensitiveWide(wideData, value->size, L".htm")))
                {
                    entryPath = fs::path(std::wstring(wideData, value->size));
                    Log(L"web entry (wide) at task+" + std::to_wstring(offset) +
                        L" = " + entryPath.wstring());
                    return true;
                }
            }
        }
        return false;
    }

    /** 诊断：打印任务对象里的可读字符串，确认字段布局。 */
    void DumpTaskStrings(void* task)
    {
        int printed = 0;
        for (uintptr_t offset = 0; offset + sizeof(MsString) <= 304 && printed < 24;
             offset += 8)
        {
            auto* value = reinterpret_cast<MsString*>(static_cast<char*>(task) + offset);
            if (value->size < 3 || value->size >= 512)
            {
                continue;
            }

            char* data = GetMsStringData(value);
            bool dumped = false;
            if (data != nullptr && !IsBadReadPtr(data, value->size))
            {
                bool printable = true;
                for (size_t i = 0; i < value->size; ++i)
                {
                    const unsigned char c = static_cast<unsigned char>(data[i]);
                    if (c < 0x20 || c == 0x7F)
                    {
                        printable = false;
                        break;
                    }
                }
                if (printable)
                {
                    Log(L"task+" + std::to_wstring(offset) + L"=\"" +
                        Utf8ToWide(data, value->size) + L"\"");
                    dumped = true;
                }
            }

            if (!dumped)
            {
                auto* wideData = reinterpret_cast<wchar_t*>(data);
                if (wideData != nullptr &&
                    !IsBadReadPtr(wideData, value->size * sizeof(wchar_t)))
                {
                    bool printable = true;
                    for (size_t i = 0; i < value->size; ++i)
                    {
                        if (wideData[i] < 0x20 || wideData[i] == 0x7F)
                        {
                            printable = false;
                            break;
                        }
                    }
                    if (printable)
                    {
                        Log(L"task+" + std::to_wstring(offset) + L"(w)=\"" +
                            std::wstring(wideData, value->size) + L"\"");
                        dumped = true;
                    }
                }
            }

            if (dumped)
            {
                ++printed;
            }
        }
    }

    /** 任务 title 为空时用壁纸目录名兜底，避免手机进度条显示 Unknown wallpaper。 */
    void EnsureWebTitle(void* task, const fs::path& entryPath)
    {
        auto* title = reinterpret_cast<MsString*>(
            static_cast<char*>(task) + g_adapt.taskTitleOffset);

        bool empty = title->size == 0;
        if (!empty && title->size < 256)
        {
            char* data = GetMsStringData(title);
            if (data != nullptr && !IsBadReadPtr(data, title->size))
            {
                const std::string current(data, title->size);
                empty = current.find_first_not_of(" \t\r\n") == std::string::npos ||
                        current == "Unknown wallpaper" || current == "unknown";
            }
        }

        if (!empty)
        {
            return;
        }

        const std::wstring name = entryPath.parent_path().filename().wstring();
        const std::string utf8 = WideToUtf8(name);
        if (utf8.empty())
        {
            return;
        }

        g_assignString(static_cast<char*>(task) + g_adapt.taskTitleOffset,
                       utf8.c_str(), utf8.size());
        Log(L"web title -> " + name);
    }

    bool CopyFileRaw(const fs::path& from, const fs::path& to)
    {
        std::ifstream in(from, std::ios::binary);
        if (!in)
        {
            return false;
        }
        std::ofstream out(to, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return false;
        }
        out << in.rdbuf();
        return out.good();
    }

    /**
     * 网页壁纸导出完成后，用完整 ZIP 替换残缺的 mpkg：
     * 在保存位置生成 <id>.zip，并删除原版生成的 mpkg。
     */
    void EnsureZipBesideMpkg(LPCWSTR target)
    {
        if (target == nullptr)
        {
            return;
        }

        const std::wstring dst(target);
        if (!EndsWithInsensitiveWide(dst.c_str(), dst.size(), L".mpkg"))
        {
            return;
        }

        const size_t slash = dst.find_last_of(L"\\/");
        const std::wstring name =
            slash == std::wstring::npos ? dst : dst.substr(slash + 1);
        if (name.size() <= 5)
        {
            return;
        }
        const std::wstring stem = name.substr(0, name.size() - 5);

        const fs::path zip = GetInstallDir() / L"projects" / L"temp" / L"mobile" /
                             L"web" / (stem + L".zip");
        std::error_code ec;
        if (!fs::is_regular_file(zip, ec))
        {
            return;
        }

        const fs::path zipTarget = fs::path(dst).parent_path() / (stem + L".zip");
        if (!CopyFileRaw(zip, zipTarget))
        {
            Log(L"export zip beside mpkg failed: " + zipTarget.wstring());
            return;
        }

        Log(L"export zip beside mpkg -> " + zipTarget.wstring());
        fs::remove(fs::path(dst), ec);
        Log(L"removed broken mpkg -> " + dst);
    }

    BOOL WINAPI HookCopyFileExW(LPCWSTR source, LPCWSTR target, LPPROGRESS_ROUTINE routine,
                                LPVOID data, LPBOOL cancel, DWORD flags)
    {
        const BOOL result =
            g_originalCopyFileExW(source, target, routine, data, cancel, flags);
        if (result)
        {
            EnsureZipBesideMpkg(target);
        }
        return result;
    }

    BOOL WINAPI HookCopyFileW(LPCWSTR source, LPCWSTR target, BOOL failIfExists)
    {
        const BOOL result = g_originalCopyFileW(source, target, failIfExists);
        if (result)
        {
            EnsureZipBesideMpkg(target);
        }
        return result;
    }

    BOOL WINAPI HookMoveFileExW(LPCWSTR source, LPCWSTR target, DWORD flags)
    {
        const BOOL result = g_originalMoveFileExW(source, target, flags);
        if (result)
        {
            EnsureZipBesideMpkg(target);
        }
        return result;
    }

    bool IsReadableMemory(const void* address, size_t size)
    {
        if (address == nullptr || size == 0)
        {
            return false;
        }

        MEMORY_BASIC_INFORMATION info = {};
        if (VirtualQuery(address, &info, sizeof(info)) == 0 ||
            info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
        {
            return false;
        }

        const uintptr_t begin = reinterpret_cast<uintptr_t>(address);
        const uintptr_t end =
            reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        return begin + size <= end;
    }

    HMODULE GetTargetModule()
    {
        HMODULE module = GetModuleHandleW(g_adapt.moduleName.c_str());
        if (module != nullptr)
        {
            return module;
        }
        // 只有旧版以 exe 为锚点时才回退；新版 DLL 未加载时必须放弃注入
        if (_wcsicmp(g_adapt.moduleName.c_str(), L"wallpaperui.exe") == 0)
        {
            return GetModuleHandleW(nullptr);
        }
        return nullptr;
    }

    struct FindWindowContext
    {
        DWORD pid = 0;
        HWND best = nullptr;
        LONG bestArea = 0;
    };

    BOOL CALLBACK EnumProcessWindows(HWND hwnd, LPARAM lParam)
    {
        auto* context = reinterpret_cast<FindWindowContext*>(lParam);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != context->pid || !IsWindowVisible(hwnd))
        {
            return TRUE;
        }

        RECT rect = {};
        if (!GetClientRect(hwnd, &rect))
        {
            return TRUE;
        }
        const LONG area = (rect.right - rect.left) * (rect.bottom - rect.top);
        if (area > context->bestArea)
        {
            context->bestArea = area;
            context->best = hwnd;
        }
        return TRUE;
    }

    /** 2.9+ 宿主不再暴露固定 HWND 偏移时，按进程枚举最大可见窗口。 */
    HWND FindMainWindow()
    {
        HWND cached = g_mainWindow.load(std::memory_order_acquire);
        if (cached != nullptr && IsWindow(cached))
        {
            return cached;
        }

        FindWindowContext context;
        context.pid = GetCurrentProcessId();
        EnumWindows(&EnumProcessWindows, reinterpret_cast<LPARAM>(&context));
        if (context.best != nullptr)
        {
            g_mainWindow.store(context.best, std::memory_order_release);
        }
        return context.best;
    }

    HWND GetHostWindow(void* host)
    {
        if (host != nullptr && g_adapt.uiHostWindowOffset != 0)
        {
            HWND candidate = *reinterpret_cast<HWND*>(
                static_cast<char*>(host) + g_adapt.uiHostWindowOffset);
            if (candidate != nullptr && IsWindow(candidate))
            {
                return candidate;
            }
        }
        return FindMainWindow();
    }

    void* GetUiHost()
    {
        HMODULE module = GetTargetModule();
        if (module == nullptr)
        {
            return nullptr;
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(module);

        auto* slot = reinterpret_cast<void**>(base + g_adapt.uiHostGlobalRva);
        if (!IsReadableMemory(slot, sizeof(void*)))
        {
            return nullptr;
        }

        void* host = *slot;
        if (!IsReadableMemory(host, 0x1000))
        {
            return nullptr;
        }
        return host;
    }

    /** 调用游戏自带的 ExecuteJavaScriptAsync（与原生回调走同一条 CEF 通道）。 */
    void ExecuteUiScript(const wchar_t* tag, const std::string& script)
    {
        void* host = GetUiHost();
        if (host == nullptr)
        {
            Log(L"ui script: UI host null (" + std::wstring(tag) + L")");
            return;
        }

        char* hostBytes = static_cast<char*>(host);
        if (g_adapt.uiHostClosingOffset != 0 &&
            *reinterpret_cast<unsigned char*>(hostBytes + g_adapt.uiHostClosingOffset) != 0)
        {
            Log(L"ui script: UI closing (" + std::wstring(tag) + L")");
            return;
        }

        void* browser = *reinterpret_cast<void**>(hostBytes + g_adapt.uiHostBrowserOffset);
        if (!IsReadableMemory(browser, 0x100))
        {
            Log(L"ui script: browser invalid (" + std::wstring(tag) + L")");
            return;
        }

        using ExecuteScriptFn = void(__fastcall*)(void*, std::string*);
        HMODULE module = GetTargetModule();
        void* directFn = nullptr;
        if (g_adapt.executeScriptRva != 0 && module != nullptr)
        {
            directFn = reinterpret_cast<void*>(
                reinterpret_cast<uintptr_t>(module) + g_adapt.executeScriptRva);
        }

        void** vtable = *reinterpret_cast<void***>(browser);
        void* slotFn = nullptr;
        if (IsReadableMemory(vtable,
                             g_adapt.executeScriptSlot + sizeof(void*)))
        {
            slotFn = vtable[g_adapt.executeScriptSlot / sizeof(void*)];
        }
        Log(L"ui script: browser=" + HexValue(reinterpret_cast<uintptr_t>(browser)) +
            L" vtable=" + HexValue(reinterpret_cast<uintptr_t>(vtable)) +
            L" slot=" + HexValue(reinterpret_cast<uintptr_t>(slotFn)) +
            L" direct=" + HexValue(reinterpret_cast<uintptr_t>(directFn)));

        ExecuteScriptFn execute = reinterpret_cast<ExecuteScriptFn>(
            directFn != nullptr ? directFn : slotFn);
        if (execute == nullptr)
        {
            Log(L"ui script: no execute function (" + std::wstring(tag) + L")");
            return;
        }

        // 与 sub_1400FF7F0 一致：std::string 以指针传入
        std::string copy = script;
        execute(browser, &copy);
        Log(L"ui script sent: " + std::wstring(tag));
    }

    // 与网页 toastr 同款成功提示；Angular 未就绪时每 250ms 重试，最多约 5 秒
    const char* kToastScript =
        "(function(){var n=0;function t(){try{"
        "if(window.__wepInjectionToastShown)return;"
        "var injector=angular.element(document.body).injector();"
        "var toastr=injector&&injector.get('toastr');"
        "if(toastr&&toastr.success){window.__wepInjectionToastShown=1;"
        "toastr.success('WallpaperEnginePlus \xE6\xB3\xA8\xE5\x85\xA5\xE6\x88\x90\xE5\x8A\x9F\xE3\x80\x82','Success');"
        "return;}}catch(e){}"
        "if(++n<20)setTimeout(t,250);}t();})();";

    // 标题栏 PLUS 徽章（与手机端一致的圆角蓝底白字），点击弹出“关于”
    const char* kPlusBadgeScript =
        "(function(){var n=0;"
        "function showAbout(){try{"
        "if(window.ui&&window.ui.shellexecute){"
        "window.ui.shellexecute('https://project.nxdyy.cn/WallpaperEnginePlus/about');"
        "}}catch(e){}}"
        "function t(){try{"
        "if(document.getElementById('wepPlusBadge'))return;"
        "var title=document.querySelector('.titlebar .title');"
        "if(!title){if(++n<20)setTimeout(t,250);return;}"
        "var style=document.getElementById('wepPlusBadgeStyle');"
        "if(!style){style=document.createElement('style');"
        "style.id='wepPlusBadgeStyle';"
        "style.textContent='.wepPlusBadge{display:inline-block;margin-left:6px;"
        "padding:0 6px;border-radius:999px;background:#3D8BFF;color:#fff;"
        "font-size:0.62em;font-weight:700;line-height:1.7;"
        "vertical-align:middle;letter-spacing:0.5px;"
        "pointer-events:auto;cursor:pointer;}';"
        "document.head.appendChild(style);}"
        "var badge=document.createElement('span');"
        "badge.id='wepPlusBadge';badge.className='wepPlusBadge';"
        "badge.textContent='PLUS';badge.title='关于 WallpaperEnginePlus';"
        "var fired=false;function trigger(ev){"
        "try{ev.stopPropagation();ev.preventDefault();}catch(e){}"
        "if(fired)return;fired=true;setTimeout(function(){fired=false;},600);"
        "showAbout();}"
        "badge.addEventListener('mousedown',trigger);"
        "badge.addEventListener('click',trigger);"
        "title.appendChild(badge);"
        "}catch(e){if(++n<20)setTimeout(t,250);}}"
        "t();})();";

    // 运行期补丁：网页壁纸允许“发送至移动设备”，并把导出菜单文案改为 zip。
    // 不修改 scripts.js，注入才有、重启即消失。
    // 关键：canUploadWallpaperToMobileDevice 是控制器的自有属性，必须遍历所有
    // scope 找到自有属性所在的控制器 scope 再覆盖；打在子 scope 上无效。
    const char* kWebMobileScript =
        "(function(){var n=0;"
        "function patchScope(s){"
        "if(!s||s.__wepMobilePatched)return;"
        "var own=false;"
        "try{own=s.hasOwnProperty('canUploadWallpaperToMobileDevice');}catch(e){}"
        "if(!own||typeof s.canUploadWallpaperToMobileDevice!=='function')return;"
        "s.__wepMobilePatched=true;"
        "s.canUploadWallpaperToMobileDevice=function(e,t){"
        "var ok=false;if(!angular.isArray(e))e=[e];"
        "angular.forEach(e,function(w){if(!w)return;"
        "var file=(w.file||'').toLowerCase();"
        "ok=ok||('downloadable'!==w.status&&"
        "('Scene'===w.type||'Video'===w.type||'Web'===w.type||t)&&"
        "(!w.localAndExternal||/\\.(mp4|webm|html)$/.test(file)));});"
        "return ok;};"
        "if(!s.__wepCtxPatched&&typeof s.callbackWallpaperAllMouse==='function'){"
        "s.__wepCtxPatched=true;"
        "var original=s.callbackWallpaperAllMouse;"
        "s.callbackWallpaperAllMouse=function(action,wallpaper,event){"
        "var result=original.apply(this,arguments);"
        "try{if(action==='right'){"
        "var allWeb=false;"
        "if(s.multiSelection&&s.multiSelection.length){"
        "allWeb=s.multiSelection.every(function(w){return w&&w.type==='Web';});"
        "}else{allWeb=!!(wallpaper&&wallpaper.type==='Web');}"
        "if(allWeb){"
        "var rewrite=function(){try{"
        "var labels=document.querySelectorAll('.ctxLabel');"
        "for(var i=0;i<labels.length;i++){"
        "var el=labels[i];"
        "if(el.textContent&&el.textContent.toLowerCase().indexOf('mpkg')>=0){"
        "el.textContent='[WEP]导出为zip文件';}}}catch(e){}};"
        "rewrite();setTimeout(rewrite,0);setTimeout(rewrite,80);"
        "}}}catch(e){}"
        "return result;};}"
        "}"
        "function walk(s){"
        "try{patchScope(s);"
        "for(var c=s&&s.$$childHead;c;c=c.$$nextSibling)walk(c);}catch(e){}"
        "}"
        "function apply(){try{"
        "var inj=angular.element(document.body).injector();"
        "if(!inj)throw 0;"
        "var root=inj.get('$rootScope');"
        "walk(root);"
        "if(typeof root.$applyAsync==='function')root.$applyAsync();"
        "n=0;"
        "}catch(e){if(++n<40)setTimeout(apply,250);}}"
        "apply();setInterval(apply,1000);})();";

    constexpr UINT kWmShowInjectionToast = WM_APP + 0x57;
    WNDPROC g_previousWndProc = nullptr;

    LRESULT CALLBACK ToastWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == kWmShowInjectionToast)
        {
            const WNDPROC previous = g_previousWndProc;
            if (previous != nullptr)
            {
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                  reinterpret_cast<LONG_PTR>(previous));
                g_previousWndProc = nullptr;
            }

            ExecuteUiScript(L"toast", kToastScript);
            ExecuteUiScript(L"plus badge", kPlusBadgeScript);
            ExecuteUiScript(L"web mobile menu", kWebMobileScript);
            return 0;
        }

        if (g_previousWndProc != nullptr)
        {
            return CallWindowProcW(g_previousWndProc, hwnd, message, wParam, lParam);
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    /** 注入成功后在 UI 线程弹出与网页 toastr 相同样式的成功提示。 */
    void ShowInjectionToast()
    {
        HWND window = nullptr;
        for (int i = 0; i < 40; ++i) // 最多等 10 秒，等待 UI 全局对象就绪
        {
            void* host = GetUiHost();
            if (host != nullptr)
            {
                char* hostBytes = static_cast<char*>(host);
                const bool closing =
                    g_adapt.uiHostClosingOffset != 0 &&
                    *reinterpret_cast<unsigned char*>(
                        hostBytes + g_adapt.uiHostClosingOffset) != 0;
                if (!closing)
                {
                    HWND candidate = GetHostWindow(host);
                    void* browser = *reinterpret_cast<void**>(
                        hostBytes + g_adapt.uiHostBrowserOffset);
                    if (candidate != nullptr && IsWindow(candidate) && browser != nullptr)
                    {
                        window = candidate;
                        break;
                    }
                }
            }
            Sleep(250);
        }

        if (window == nullptr)
        {
            Log(L"toast: UI window not ready");
            return;
        }
        Log(L"toast: UI window found hwnd=" +
            std::to_wstring(static_cast<unsigned long long>(
                reinterpret_cast<uintptr_t>(window))));

        if (g_previousWndProc == nullptr)
        {
            const WNDPROC previous = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
                window, GWLP_WNDPROC,
                reinterpret_cast<LONG_PTR>(&ToastWndProc)));
            if (previous == nullptr)
            {
                Log(L"toast: subclass failed");
                return;
            }
            g_previousWndProc = previous;
        }

        // 转到 UI 线程再调用 CEF，避免跨线程操作浏览器对象
        PostMessageW(window, kWmShowInjectionToast, 0, 0);
        Log(L"toast: posted to UI thread");
    }

    // ---------------------------------------------------------------- 独立“关于”窗口

    struct AboutWindowContext
    {
        HWND owner = nullptr;
    };

    std::atomic<HWND> g_aboutWindow{ nullptr };
    std::atomic<bool> g_aboutCreating{ false };
    HFONT g_aboutTitleFont = nullptr;
    HFONT g_aboutTextFont = nullptr;
    constexpr int kAboutButtonId = 1001;

    int GetSystemDpi()
    {
        HDC dc = GetDC(nullptr);
        const int dpi = dc != nullptr ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
        if (dc != nullptr)
        {
            ReleaseDC(nullptr, dc);
        }
        return dpi > 0 ? dpi : 96;
    }

    LRESULT CALLBACK AboutWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case WM_CREATE:
        {
            const int dpi = GetSystemDpi();
            const auto scale = [dpi](int value) { return MulDiv(value, dpi, 96); };

            g_aboutTitleFont = CreateFontW(
                -scale(24), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
            g_aboutTextFont = CreateFontW(
                -scale(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

            const auto createLabel = [&](const wchar_t* text, int x, int y,
                                         int width, int height, HFONT font)
            {
                HWND label = CreateWindowExW(
                    0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT,
                    scale(x), scale(y), scale(width), scale(height),
                    hwnd, nullptr, nullptr, nullptr);
                if (label != nullptr && font != nullptr)
                {
                    SendMessageW(label, WM_SETFONT,
                                 reinterpret_cast<WPARAM>(font), TRUE);
                }
                return label;
            };

            createLabel(L"WallpaperEnginePlus", 24, 18, 372, 34, g_aboutTitleFont);
            createLabel(L"Wallpaper Engine 电脑端增强补丁",
                        24, 58, 372, 22, g_aboutTextFont);
            createLabel(L"版本：2.0-rc1", 24, 86, 372, 22, g_aboutTextFont);
            createLabel(L"项目主页：github.com/nxdyy/WallpaperEnginePlus",
                        24, 114, 372, 22, g_aboutTextFont);

            HWND button = CreateWindowExW(
                0, L"BUTTON", L"确定",
                WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                scale(312), scale(158), scale(84), scale(30),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAboutButtonId)),
                nullptr, nullptr);
            if (button != nullptr && g_aboutTextFont != nullptr)
            {
                SendMessageW(button, WM_SETFONT,
                             reinterpret_cast<WPARAM>(g_aboutTextFont), TRUE);
            }
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == kAboutButtonId || LOWORD(wParam) == IDCANCEL)
            {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (g_aboutTitleFont != nullptr)
            {
                DeleteObject(g_aboutTitleFont);
                g_aboutTitleFont = nullptr;
            }
            if (g_aboutTextFont != nullptr)
            {
                DeleteObject(g_aboutTextFont);
                g_aboutTextFont = nullptr;
            }
            g_aboutWindow.store(nullptr);
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    DWORD WINAPI AboutThreadProc(LPVOID parameter)
    {
        auto* context = static_cast<AboutWindowContext*>(parameter);
        HWND owner = context != nullptr ? context->owner : nullptr;
        delete context;

        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW windowClass = {};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &AboutWndProc;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        windowClass.lpszClassName = L"WallpaperEnginePlusAbout";
        if (RegisterClassExW(&windowClass) == 0 &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            Log(L"about: register class failed");
            g_aboutCreating.store(false);
            return 0;
        }

        const int dpi = GetSystemDpi();
        RECT rect = { 0, 0, MulDiv(420, dpi, 96), MulDiv(210, dpi, 96) };
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
        AdjustWindowRectEx(&rect, style, FALSE, 0);
        const int width = rect.right - rect.left;
        const int height = rect.bottom - rect.top;

        int x = 0;
        int y = 0;
        RECT ownerRect = {};
        if (owner != nullptr && IsWindow(owner) && GetWindowRect(owner, &ownerRect))
        {
            x = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
            y = ownerRect.top + ((ownerRect.bottom - ownerRect.top) - height) / 2;
        }
        else
        {
            x = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
            y = (GetSystemMetrics(SM_CYSCREEN) - height) / 2;
        }

        HWND hwnd = CreateWindowExW(
            0, windowClass.lpszClassName, L"关于 WallpaperEnginePlus",
            style | WS_VISIBLE, x, y, width, height,
            owner, nullptr, instance, nullptr);
        if (hwnd == nullptr)
        {
            Log(L"about: create window failed");
            g_aboutCreating.store(false);
            return 0;
        }

        g_aboutWindow.store(hwnd);
        g_aboutCreating.store(false);
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);

        MSG msg = {};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return 0;
    }

    void ShowAboutWindow()
    {
        HWND existing = g_aboutWindow.load();
        if (existing != nullptr && IsWindow(existing))
        {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
            Log(L"about: existing window activated");
            return;
        }

        bool expected = false;
        if (!g_aboutCreating.compare_exchange_strong(expected, true))
        {
            return;
        }

        HWND owner = nullptr;
        void* host = GetUiHost();
        if (host != nullptr)
        {
            owner = GetHostWindow(host);
        }

        auto* context = new (std::nothrow) AboutWindowContext();
        if (context == nullptr)
        {
            g_aboutCreating.store(false);
            return;
        }
        context->owner = owner;

        HANDLE thread = CreateThread(nullptr, 0, &AboutThreadProc, context, 0, nullptr);
        if (thread == nullptr)
        {
            delete context;
            g_aboutCreating.store(false);
            return;
        }
        CloseHandle(thread);
        Log(L"about: window thread started");
    }

    using ShellExecuteWFn = HINSTANCE(WINAPI*)(HWND, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, INT);
    using ShellExecuteExWFn = BOOL(WINAPI*)(LPSHELLEXECUTEINFOW);
    ShellExecuteWFn g_originalShellExecuteW = nullptr;
    ShellExecuteExWFn g_originalShellExecuteExW = nullptr;

    bool IsAboutMarker(const wchar_t* text)
    {
        if (text == nullptr)
        {
            return false;
        }
        return _wcsicmp(text, L"https://project.nxdyy.cn/WallpaperEnginePlus/about") == 0 ||
               _wcsicmp(text, L"wep-about://show") == 0;
    }

    HINSTANCE WINAPI HookShellExecuteW(HWND hwnd, LPCWSTR operation, LPCWSTR file,
                                       LPCWSTR parameters, LPCWSTR directory, INT show)
    {
        if (IsAboutMarker(file))
        {
            Log(L"about: marker via ShellExecuteW");
            ShowAboutWindow();
            return reinterpret_cast<HINSTANCE>(33);
        }
        return g_originalShellExecuteW(hwnd, operation, file, parameters, directory, show);
    }

    BOOL WINAPI HookShellExecuteExW(LPSHELLEXECUTEINFOW info)
    {
        if (info != nullptr && IsAboutMarker(info->lpFile))
        {
            Log(L"about: marker via ShellExecuteExW");
            ShowAboutWindow();
            info->hInstApp = reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(33));
            return TRUE;
        }
        return g_originalShellExecuteExW(info);
    }

    // ---------------------------------------------------------------- 场景 mpkg 音频合并

    struct MsWString
    {
        wchar_t buffer[8];
        size_t size;
        size_t capacity;
    };

    wchar_t* GetMsWStringData(MsWString* value)
    {
        if (value == nullptr)
        {
            return nullptr;
        }
        if (value->capacity <= 7)
        {
            return value->buffer;
        }

        wchar_t* pointer = nullptr;
        std::memcpy(&pointer, value->buffer, sizeof(pointer));
        return pointer;
    }

    std::string ReadTaskString(void* task, uintptr_t offset)
    {
        auto* value = reinterpret_cast<MsString*>(static_cast<char*>(task) + offset);
        if (value->size == 0 || value->size > kMaxTaskPathLength)
        {
            return {};
        }

        char* data = GetMsStringData(value);
        if (data == nullptr || IsBadReadPtr(data, value->size))
        {
            return {};
        }
        return std::string(data, value->size);
    }

    bool ReadFileToBuffer(const fs::path& path, std::string& buffer)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            return false;
        }

        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        if (size < 0)
        {
            return false;
        }
        in.seekg(0, std::ios::beg);

        buffer.resize(static_cast<size_t>(size));
        if (size > 0 && !in.read(buffer.data(), static_cast<std::streamsize>(size)))
        {
            return false;
        }
        return true;
    }

    bool StartsWithInsensitive(const std::string& text, const char* prefix)
    {
        const size_t length = std::strlen(prefix);
        if (text.size() < length)
        {
            return false;
        }
        for (size_t i = 0; i < length; ++i)
        {
            char left = text[i];
            char right = prefix[i];
            if (left >= 'A' && left <= 'Z')
            {
                left = static_cast<char>(left - 'A' + 'a');
            }
            if (right >= 'A' && right <= 'Z')
            {
                right = static_cast<char>(right - 'A' + 'a');
            }
            if (left != right)
            {
                return false;
            }
        }
        return true;
    }

    /**
     * 仅当目标设备在 config.json 里的名称以 [WEP] 开头时才启用声音修复，
     * 避免影响其他手机。
     *
     * config.json 里设备对象的字段顺序不固定（新版可能把 name 放在 id 前面），
     * 因此按“包含该 id 的 JSON 对象”而不是“id 之后第一个 name”来匹配。
     */
    bool IsWepDevice(const std::string& deviceId)
    {
        if (deviceId.empty() || deviceId.size() > 256)
        {
            return false;
        }

        std::string config;
        if (!ReadFileToBuffer(GetInstallDir() / L"config.json", config))
        {
            return false;
        }

        // 从 JSON 对象文本里取出某个键对应的字符串值
        auto stringValue = [](const std::string& object, const char* key,
                              std::string& value) -> bool
        {
            const size_t keyPos = object.find(key);
            if (keyPos == std::string::npos)
            {
                return false;
            }
            const size_t colon = object.find(':', keyPos + std::strlen(key));
            if (colon == std::string::npos)
            {
                return false;
            }
            const size_t quote1 = object.find('"', colon + 1);
            if (quote1 == std::string::npos)
            {
                return false;
            }
            const size_t quote2 = object.find('"', quote1 + 1);
            if (quote2 == std::string::npos)
            {
                return false;
            }
            value.assign(object, quote1 + 1, quote2 - quote1 - 1);
            return true;
        };

        size_t pos = 0;
        while ((pos = config.find(deviceId, pos)) != std::string::npos)
        {
            // 设备对象范围：包含该 id 的最内层 { ... }
            const size_t objectStart = config.rfind('{', pos);
            size_t objectEnd = config.find('}', pos);
            if (objectStart == std::string::npos || objectEnd == std::string::npos ||
                objectEnd <= objectStart || objectEnd - objectStart > 8192)
            {
                pos += deviceId.size();
                continue;
            }

            const std::string object =
                config.substr(objectStart, objectEnd - objectStart + 1);
            std::string id;
            std::string name;
            if (stringValue(object, "\"id\"", id) &&
                stringValue(object, "\"name\"", name) &&
                id == deviceId && StartsWithInsensitive(name, "[WEP]"))
            {
                return true;
            }
            pos += deviceId.size();
        }
        return false;
    }

    /**
     * 在任务对象的各个字符串字段里查找 [WEP] 设备 ID。
     * 不同版本任务对象字段顺序可能调整，不能只信任固定偏移 +0。
     */
    bool TaskHasWepDevice(void* task)
    {
        static const uintptr_t kCandidates[] = {0, 32, 64, 128, 160};
        std::wstring dumped;
        for (const uintptr_t offset : kCandidates)
        {
            const std::string value = ReadTaskString(task, offset);
            if (value.empty() || value.size() > 256)
            {
                continue;
            }
            if (!dumped.empty())
            {
                dumped += L", ";
            }
            dumped += L"+" + std::to_wstring(offset) + L"=\"" +
                      Utf8ToWide(value.c_str(), value.size()) + L"\"";
            if (IsWepDevice(value))
            {
                Log(L"scene mpkg: [WEP] device matched at task+" +
                    std::to_wstring(offset));
                return true;
            }
        }
        Log(L"scene mpkg: no [WEP] device in task fields" +
            (dumped.empty() ? std::wstring() : L" (" + dumped + L")"));
        return false;
    }

    struct PkgEntry
    {
        std::string path;
        int32_t offset = 0;
        int32_t length = 0;
    };

    struct PkgArchive
    {
        std::string magic;
        std::string data;
        size_t dataStart = 0;
        std::vector<PkgEntry> entries;

        const char* EntryData(const PkgEntry& entry) const
        {
            return data.data() + dataStart + static_cast<size_t>(entry.offset);
        }
    };

    bool ParsePkg(const fs::path& path, PkgArchive& archive)
    {
        if (!ReadFileToBuffer(path, archive.data))
        {
            Log(L"mpkg: read failed " + path.wstring());
            return false;
        }

        const std::string& buffer = archive.data;
        size_t pos = 0;

        auto readI32 = [&](int32_t& value) -> bool
        {
            if (pos + sizeof(int32_t) > buffer.size())
            {
                return false;
            }
            std::memcpy(&value, buffer.data() + pos, sizeof(value));
            pos += sizeof(value);
            return true;
        };

        int32_t magicLength = 0;
        if (!readI32(magicLength) || magicLength <= 0 ||
            pos + static_cast<size_t>(magicLength) > buffer.size())
        {
            return false;
        }
        archive.magic.assign(buffer.data() + pos, static_cast<size_t>(magicLength));
        pos += static_cast<size_t>(magicLength);

        int32_t count = 0;
        if (!readI32(count) || count < 0 || count > 100000)
        {
            return false;
        }

        archive.entries.clear();
        archive.entries.reserve(static_cast<size_t>(count));
        for (int32_t i = 0; i < count; ++i)
        {
            int32_t pathLength = 0;
            if (!readI32(pathLength) || pathLength < 0 ||
                pos + static_cast<size_t>(pathLength) > buffer.size())
            {
                return false;
            }

            PkgEntry entry;
            entry.path.assign(buffer.data() + pos, static_cast<size_t>(pathLength));
            pos += static_cast<size_t>(pathLength);

            if (!readI32(entry.offset) || !readI32(entry.length) ||
                entry.offset < 0 || entry.length < 0)
            {
                return false;
            }
            archive.entries.push_back(std::move(entry));
        }

        archive.dataStart = pos;
        for (const auto& entry : archive.entries)
        {
            if (static_cast<size_t>(entry.offset) + static_cast<size_t>(entry.length) >
                buffer.size() - archive.dataStart)
            {
                return false;
            }
        }
        return true;
    }

    const PkgEntry* FindPkgEntry(const PkgArchive& archive, const char* name)
    {
        for (const auto& entry : archive.entries)
        {
            if (entry.path == name)
            {
                return &entry;
            }
        }
        return nullptr;
    }

    void SetPreviewValue(std::string& json, const char* fileName)
    {
        const size_t key = json.find("\"preview\"");
        if (key == std::string::npos)
        {
            return;
        }

        const size_t colon = json.find(':', key + 9);
        if (colon == std::string::npos)
        {
            return;
        }

        const size_t quote1 = json.find('"', colon + 1);
        if (quote1 == std::string::npos)
        {
            return;
        }

        const size_t quote2 = json.find('"', quote1 + 1);
        if (quote2 == std::string::npos)
        {
            return;
        }

        json.replace(quote1 + 1, quote2 - quote1 - 1, fileName);
    }

    struct OutputPkgEntry
    {
        std::string path;
        const char* data = nullptr;
        size_t size = 0;
    };

    bool WriteMergedPkg(const fs::path& outputPath, const std::string& magic,
                        const std::vector<OutputPkgEntry>& entries)
    {
        std::ofstream out(outputPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return false;
        }

        auto writeI32 = [&out](int32_t value)
        {
            out.write(reinterpret_cast<const char*>(&value), sizeof(value));
        };

        writeI32(static_cast<int32_t>(magic.size()));
        out.write(magic.data(), static_cast<std::streamsize>(magic.size()));
        writeI32(static_cast<int32_t>(entries.size()));

        int64_t offset = 0;
        for (const auto& entry : entries)
        {
            if (entry.size > static_cast<size_t>(0x7FFFFFFF) ||
                offset > 0x7FFFFFFF)
            {
                return false;
            }

            writeI32(static_cast<int32_t>(entry.path.size()));
            out.write(entry.path.data(),
                      static_cast<std::streamsize>(entry.path.size()));
            writeI32(static_cast<int32_t>(offset));
            writeI32(static_cast<int32_t>(entry.size));
            offset += static_cast<int64_t>(entry.size);
        }

        for (const auto& entry : entries)
        {
            out.write(entry.data, static_cast<std::streamsize>(entry.size));
        }

        return out.good();
    }

    /**
     * 合并电脑版 scene.pkg 与官方转码器生成的移动版 mpkg：
     * - project.json 使用移动版并修正 preview 指向电脑版预览图
     * - 同名条目一律优先使用移动版：官方转码器已适配移动端着色器/纹理/场景配置，
     *   不能用“长度不同”判断是否替换（存在内容不同但字节数相同的文件，
     *   例如 shaders/effects/vhs.frag）；scene.json 也必须用移动版，
     *   否则会丢失 texturereduction，手机端按 1 倍尺寸读取已缩小的纹理会黑屏
     * - 仅电脑版存在的条目（sounds/* 音频等）从电脑版保留
     * - 仅移动版存在的条目（转码器额外写入的文件）也一并保留
     * - 包魔数沿用官方移动版 mpkg 的版本号
     */
    bool BuildMergedSceneMpkg(const fs::path& pkgPath, const fs::path& mpkgPath,
                              const fs::path& wallpaperDir, const fs::path& outputPath)
    {
        PkgArchive pkg;
        PkgArchive mpkg;
        if (!ParsePkg(pkgPath, pkg) || !ParsePkg(mpkgPath, mpkg))
        {
            return false;
        }

        const PkgEntry* projectEntry = FindPkgEntry(mpkg, "project.json");
        if (projectEntry == nullptr)
        {
            Log(L"mpkg merge: project.json missing");
            return false;
        }

        std::string projectJson(mpkg.EntryData(*projectEntry),
                                static_cast<size_t>(projectEntry->length));

        // 预览图：优先电脑版动画 gif，其次参考 mpkg，最后电脑版静态图
        std::string previewData;
        std::string previewName;
        if (ReadFileToBuffer(wallpaperDir / L"preview.gif", previewData) &&
            !previewData.empty())
        {
            previewName = "preview.gif";
        }
        else if (const PkgEntry* gif = FindPkgEntry(mpkg, "preview.gif"))
        {
            previewData.assign(mpkg.EntryData(*gif), static_cast<size_t>(gif->length));
            previewName = "preview.gif";
        }
        else if (const PkgEntry* jpg = FindPkgEntry(mpkg, "preview.jpg"))
        {
            previewData.assign(mpkg.EntryData(*jpg), static_cast<size_t>(jpg->length));
            previewName = "preview.jpg";
        }
        else if (ReadFileToBuffer(wallpaperDir / L"preview.jpg", previewData) &&
                 !previewData.empty())
        {
            previewName = "preview.jpg";
        }

        if (!previewName.empty())
        {
            SetPreviewValue(projectJson, previewName.c_str());
        }

        std::vector<OutputPkgEntry> output;
        output.push_back({"project.json", projectJson.data(), projectJson.size()});
        if (!previewName.empty() && !previewData.empty())
        {
            output.push_back({previewName, previewData.data(), previewData.size()});
        }

        std::set<std::string> emitted;
        emitted.insert("project.json");
        if (!previewName.empty())
        {
            emitted.insert(previewName);
        }

        // 电脑版条目：同名条目优先取移动版（移动端适配版本），
        // 仅电脑版有的条目（音频等）原样保留
        size_t mobileAdapted = 0;
        for (const auto& entry : pkg.entries)
        {
            if (!emitted.insert(entry.path).second)
            {
                continue; // project.json / preview 已单独处理
            }

            if (const PkgEntry* mobile = FindPkgEntry(mpkg, entry.path.c_str()))
            {
                output.push_back({entry.path, mpkg.EntryData(*mobile),
                                  static_cast<size_t>(mobile->length)});
                if (mobile->length != entry.length ||
                    std::memcmp(mpkg.EntryData(*mobile), pkg.EntryData(entry),
                                static_cast<size_t>(entry.length)) != 0)
                {
                    ++mobileAdapted;
                }
            }
            else
            {
                output.push_back({entry.path, pkg.EntryData(entry),
                                  static_cast<size_t>(entry.length)});
            }
        }

        // 仅移动版存在的条目（转码器额外写入的文件）也要保留，避免 project.json 引用缺失
        size_t mobileOnly = 0;
        for (const auto& entry : mpkg.entries)
        {
            if (!emitted.insert(entry.path).second)
            {
                continue;
            }
            output.push_back({entry.path, mpkg.EntryData(entry),
                              static_cast<size_t>(entry.length)});
            ++mobileOnly;
        }

        const std::string magic = mpkg.magic.empty() ? "PKGM0020" : mpkg.magic;
        Log(L"mpkg merge: entries=" + std::to_wstring(output.size()) +
            L" mobile=" + std::to_wstring(mobileAdapted) +
            L" mobile_only=" + std::to_wstring(mobileOnly) +
            L" magic=" + Utf8ToWide(magic.c_str(), magic.size()) +
            L" preview=" + Utf8ToWide(previewName.c_str(), previewName.size()));
        return WriteMergedPkg(outputPath, magic, output);
    }

    /**
     * 场景壁纸上传前：把原版生成的 mpkg 与电脑版 scene.pkg 合并成带音频的 mpkg，
     * 文件名加 WEP_ 前缀后再交给上传队列。
     */
    void TryConvertSceneMpkg(void* task)
    {
        const std::string fileName = ReadTaskString(task, g_adapt.taskFileOffset);
        if (fileName.empty() ||
            !EndsWithInsensitive(fileName.c_str(), fileName.size(), ".mpkg"))
        {
            return;
        }

        auto* source = reinterpret_cast<MsWString*>(
            static_cast<char*>(task) + g_adapt.taskSourceOffset);
        if (source->size == 0 || source->size > kMaxTaskPathLength)
        {
            return;
        }

        wchar_t* sourceData = GetMsWStringData(source);
        if (sourceData == nullptr)
        {
            return;
        }

        const fs::path sourcePath(sourceData, sourceData + source->size);
        std::error_code ec;

        // 场景壁纸的源路径通常是 <id>\scene.pkg；若给的是目录/其它文件则回退探测
        fs::path pkgPath;
        fs::path wallpaperDir;
        if (EndsWithInsensitiveWide(sourceData, source->size, L"scene.pkg"))
        {
            pkgPath = sourcePath;
            wallpaperDir = sourcePath.parent_path();
        }
        else
        {
            const fs::path candidate = sourcePath.has_extension()
                ? sourcePath.parent_path() : sourcePath;
            if (!fs::is_regular_file(candidate / L"scene.pkg", ec) ||
                !fs::is_regular_file(candidate / L"project.json", ec))
            {
                return; // 非场景壁纸
            }
            pkgPath = candidate / L"scene.pkg";
            wallpaperDir = candidate;
        }

        if (!fs::is_regular_file(pkgPath, ec) || !fs::is_directory(wallpaperDir, ec))
        {
            Log(L"scene mpkg: source missing " + pkgPath.wstring());
            return;
        }

        if (!TaskHasWepDevice(task))
        {
            Log(L"scene mpkg: not a [WEP] device, skip audio merge");
            return;
        }

        fs::path mpkgPath = PathFromGameString(fileName.c_str(), fileName.size());
        if (!mpkgPath.is_absolute())
        {
            mpkgPath = GetInstallDir() / L"projects" / L"temp" / L"mobile" / mpkgPath;
        }
        if (!fs::is_regular_file(mpkgPath, ec))
        {
            // 个别版本的任务文件字段只带文件名或带子目录，回退到转码输出目录按文件名查找
            const fs::path fallback = GetInstallDir() / L"projects" / L"temp" / L"mobile" /
                mpkgPath.filename();
            if (fs::is_regular_file(fallback, ec))
            {
                mpkgPath = fallback;
                Log(L"scene mpkg: fallback path " + mpkgPath.wstring());
            }
        }
        if (!fs::is_regular_file(mpkgPath, ec))
        {
            Log(L"scene mpkg: generated mpkg missing " + mpkgPath.wstring());
            return;
        }

        const fs::path outputPath =
            mpkgPath.parent_path() / (L"WEP_" + mpkgPath.stem().wstring() + L".mpkg");
        if (!BuildMergedSceneMpkg(pkgPath, mpkgPath, wallpaperDir, outputPath))
        {
            Log(L"scene mpkg: merge failed");
            return;
        }

        const std::string outputUtf8 = WideToUtf8(outputPath.wstring());
        if (outputUtf8.empty())
        {
            return;
        }
        g_assignString(static_cast<char*>(task) + g_adapt.taskFileOffset,
                       outputUtf8.c_str(), outputUtf8.size());
        Log(L"scene mpkg -> " + outputPath.wstring());
    }

    __int64 __fastcall HookHandler(__int64 self, void* method, void* args)
    {
        if (self != 0)
        {
            g_self.store(reinterpret_cast<void*>(self), std::memory_order_release);
        }

        g_currentMethod.clear();
        if (method != nullptr)
        {
            auto* name = reinterpret_cast<MsString*>(method);
            if (name->size > 0 && name->size < 128)
            {
                char* nameData = GetMsStringData(name);
                if (nameData != nullptr)
                {
                    g_currentMethod.assign(nameData, name->size);
                }
            }
        }

        return g_originalHandler(self, method, args);
    }

    __int64 __fastcall HookQueuePush(void* queue, void* task)
    {
        void* self = g_self.load(std::memory_order_acquire);

        // 上传队列：转码完成后，先把场景 mpkg 合并成带音频的 WEP_ 版本
        if (self != nullptr && task != nullptr &&
            queue == static_cast<char*>(self) + g_adapt.uploadQueueOffset)
        {
            TryConvertSceneMpkg(task);
        }

        if (self != nullptr && task != nullptr &&
            queue == static_cast<char*>(self) + g_adapt.requestQueueOffset)
        {
            Log(L"queue2944 method=" +
                Utf8ToWide(g_currentMethod.c_str(), g_currentMethod.size()));
            DumpTaskStrings(task);

            fs::path entryPath;
            if (FindWebEntry(task, entryPath))
            {
                EnsureWebTitle(task, entryPath);

                std::string zipPath;
                if (BuildWebZip(entryPath, zipPath))
                {
                    if (g_currentMethod == "exportMobilePkg")
                    {
                        // 导出：原版转码器只打包 project.json/预览图，
                        // 这里额外把完整 ZIP 放到同一导出目录（projects\temp\mobile）
                        const fs::path zipFile =
                            PathFromGameString(zipPath.c_str(), zipPath.size());
                        const fs::path exportDir =
                            GetInstallDir() / L"projects" / L"temp" / L"mobile";
                        std::error_code ec;
                        fs::create_directories(exportDir, ec);
                        const fs::path exportZip =
                            exportDir / (zipFile.stem().wstring() + L".zip");
                        fs::copy_file(zipFile, exportZip,
                                       fs::copy_options::overwrite_existing, ec);
                        if (ec)
                        {
                            Log(L"export zip copy failed: " +
                                std::to_wstring(ec.value()));
                        }
                        else
                        {
                            Log(L"export zip -> " + exportZip.wstring());
                        }
                    }
                    else
                    {
                        // 发送至移动设备：把待发送文件替换成 ZIP，跳过转码队列
                        g_assignString(
                            static_cast<char*>(task) + g_adapt.taskFileOffset,
                            zipPath.c_str(), zipPath.size());

                        const __int64 result = g_originalQueuePush(
                            static_cast<char*>(self) + g_adapt.uploadQueueOffset, task);

                        g_kickWorker(self, 1);
                        Log(L"web zip -> " +
                            Utf8ToWide(zipPath.c_str(), zipPath.size()));
                        return result;
                    }
                }
            }
        }

        return g_originalQueuePush(queue, task);
    }

    DWORD WINAPI InitThread(LPVOID)
    {
        g_logPath = (GetInstallDir() / L"we_web_hook.log").wstring();
        Log(L"================ WallpaperEnginePlus module loaded ================");
        Log(L"build=r19 pid=" + std::to_wstring(GetCurrentProcessId()));

        wchar_t modulePath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH) > 0)
        {
            Log(L"process=" + std::wstring(modulePath));
        }
        g_runningVersion = DetectRunningVersion();
        Log(L"wallpaperui version=" +
            AsciiToWide(g_runningVersion.empty() ? "unknown" : g_runningVersion));

        const wchar_t* commandLine = GetCommandLineW();
        if (commandLine != nullptr)
        {
            std::wstring shortCommand(commandLine);
            if (shortCommand.size() > 300)
            {
                shortCommand = shortCommand.substr(0, 300) + L"...";
            }
            Log(L"command line=" + shortCommand);
        }

        if (commandLine == nullptr || wcsstr(commandLine, L"-weuimain") == nullptr)
        {
            Log(L"not the browse UI process, skip");
            return 0;
        }

        // 读取 DLL 同目录的 adaptation.json；失败时使用内置默认值并继续
        LoadAdaptation();

        const uintptr_t base = reinterpret_cast<uintptr_t>(GetTargetModule());
        if (base == 0)
        {
            Log(L"target module not loaded: " + g_adapt.moduleName);
            return 0;
        }
        Log(L"module=" + g_adapt.moduleName + L" base=" +
            std::to_wstring(static_cast<unsigned long long>(base)));
        g_assignString = reinterpret_cast<AssignFn>(base + g_adapt.assignRva);
        g_kickWorker = reinterpret_cast<KickFn>(base + g_adapt.kickRva);

        const MH_STATUS initStatus = MH_Initialize();
        if (initStatus != MH_OK)
        {
            Log(L"MH_Initialize failed status=" + std::to_wstring(static_cast<int>(initStatus)) +
                L" (the DLL may already be injected in this process; restart the browser window)");
            return 0;
        }

        const MH_STATUS handlerStatus = MH_CreateHook(
            reinterpret_cast<void*>(base + g_adapt.handlerRva),
            &HookHandler,
            reinterpret_cast<void**>(&g_originalHandler));
        const MH_STATUS queueStatus = MH_CreateHook(
            reinterpret_cast<void*>(base + g_adapt.queuePushRva),
            &HookQueuePush,
            reinterpret_cast<void**>(&g_originalQueuePush));

        Log(L"hooks ui: handler=" + std::to_wstring(static_cast<int>(handlerStatus)) +
            L", queue=" + std::to_wstring(static_cast<int>(queueStatus)));
        if (handlerStatus != MH_OK || queueStatus != MH_OK)
        {
            Log(L"MH_CreateHook ui failed: " +
                std::to_wstring(static_cast<int>(handlerStatus)) + L", " +
                std::to_wstring(static_cast<int>(queueStatus)));
            return 0;
        }

        // 导出完成时用完整 ZIP 替换残缺 mpkg（只对网页壁纸生效）
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        if (kernel32 != nullptr)
        {
            const MH_STATUS copyExStatus = MH_CreateHook(
                reinterpret_cast<void*>(GetProcAddress(kernel32, "CopyFileExW")),
                &HookCopyFileExW,
                reinterpret_cast<void**>(&g_originalCopyFileExW));
            const MH_STATUS copyStatus = MH_CreateHook(
                reinterpret_cast<void*>(GetProcAddress(kernel32, "CopyFileW")),
                &HookCopyFileW,
                reinterpret_cast<void**>(&g_originalCopyFileW));
            const MH_STATUS moveStatus = MH_CreateHook(
                reinterpret_cast<void*>(GetProcAddress(kernel32, "MoveFileExW")),
                &HookMoveFileExW,
                reinterpret_cast<void**>(&g_originalMoveFileExW));
            Log(L"hooks kernel32: CopyFileExW=" + std::to_wstring(static_cast<int>(copyExStatus)) +
                L", CopyFileW=" + std::to_wstring(static_cast<int>(copyStatus)) +
                L", MoveFileExW=" + std::to_wstring(static_cast<int>(moveStatus)));
        }
        else
        {
            Log(L"kernel32 not found, export zip hooks skipped");
        }

        // 标题栏 PLUS 点击：拦截标记 URL，改为弹独立的“关于”窗口
        HMODULE shell32 = GetModuleHandleW(L"shell32.dll");
        if (shell32 != nullptr)
        {
            const MH_STATUS shellExecuteStatus = MH_CreateHook(
                reinterpret_cast<void*>(GetProcAddress(shell32, "ShellExecuteW")),
                &HookShellExecuteW,
                reinterpret_cast<void**>(&g_originalShellExecuteW));
            const MH_STATUS shellExecuteExStatus = MH_CreateHook(
                reinterpret_cast<void*>(GetProcAddress(shell32, "ShellExecuteExW")),
                &HookShellExecuteExW,
                reinterpret_cast<void**>(&g_originalShellExecuteExW));
            Log(L"hooks shell32: ShellExecuteW=" + std::to_wstring(static_cast<int>(shellExecuteStatus)) +
                L", ShellExecuteExW=" + std::to_wstring(static_cast<int>(shellExecuteExStatus)));
        }
        else
        {
            Log(L"shell32 not found, about window hook skipped");
        }

        const MH_STATUS enableStatus = MH_EnableHook(MH_ALL_HOOKS);
        if (enableStatus != MH_OK)
        {
            Log(L"MH_EnableHook failed status=" + std::to_wstring(static_cast<int>(enableStatus)));
            return 0;
        }
        Log(L"MH_EnableHook ok");

        Log(L"hooks installed (build r19, wallpaperui.dll module base, adaptation.json)");
        if (g_runningVersion != g_latestVersion)
        {
            Log(L"version mismatch: running=" +
                AsciiToWide(g_runningVersion.empty() ? "unknown" : g_runningVersion) +
                L" latest=" + AsciiToWide(g_latestVersion) +
                L", continue injection");
            ShowVersionWarning();
        }
        ShowInjectionToast();
        return 0;
    }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (thread != nullptr)
        {
            CloseHandle(thread);
        }
    }

    return TRUE;
}
