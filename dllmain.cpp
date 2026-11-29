#include "pch.h"
#include "zip_writer.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <new>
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

    // wallpaperui.exe 2.8.0.42
    constexpr uintptr_t kHandlerRva = 0x23650;      // OnBrowseWallpaperObjectMethodCall
    constexpr uintptr_t kQueuePushRva = 0x448F0;    // 任务队列 push
    constexpr uintptr_t kAssignRva = 0x4D0F0;       // std::string::assign
    constexpr uintptr_t kKickRva = 0x3AAF0;         // 唤醒上传 worker

    constexpr uintptr_t kRequestQueueOffset = 2944; // 待转码队列
    constexpr uintptr_t kUploadQueueOffset = 2984;  // 直接上传队列
    constexpr uintptr_t kTaskSourceOffset = 96;     // std::wstring 源文件（网页 index.html / 场景 scene.pkg）
    constexpr uintptr_t kTaskTitleOffset = 128;     // std::string 标题
    constexpr uintptr_t kTaskFileOffset = 160;      // std::string 文件路径
    constexpr size_t kMaxTaskPathLength = 32768;

    // UI 宿主全局对象（wallpaperui.exe 2.8.0.42，qword_140BE19F0）
    constexpr uintptr_t kUiHostGlobalRva = 0xBE19F0; // 全局 UI 宿主
    constexpr uintptr_t kUiHostBrowserOffset = 328;  // +328 CEF 客户端（虚表 +88 = ExecuteJavaScriptAsync）
    constexpr uintptr_t kUiHostWindowOffset = 336;   // +336 主窗口 HWND
    constexpr uintptr_t kUiHostClosingOffset = 513;  // +513 关闭中标志
    constexpr uintptr_t kExecuteScriptSlot = 88;     // 浏览器对象虚表槽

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
            static_cast<char*>(task) + kTaskTitleOffset);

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

        g_assignString(static_cast<char*>(task) + kTaskTitleOffset,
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

    void* GetUiHost()
    {
        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        auto* slot = reinterpret_cast<void**>(base + kUiHostGlobalRva);
        return *slot;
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
        if (*reinterpret_cast<unsigned char*>(hostBytes + kUiHostClosingOffset) != 0)
        {
            Log(L"ui script: UI closing (" + std::wstring(tag) + L")");
            return;
        }

        void* browser = *reinterpret_cast<void**>(hostBytes + kUiHostBrowserOffset);
        if (browser == nullptr)
        {
            Log(L"ui script: browser null (" + std::wstring(tag) + L")");
            return;
        }

        void** vtable = *reinterpret_cast<void***>(browser);
        if (vtable == nullptr)
        {
            return;
        }

        using ExecuteScriptFn = void(__fastcall*)(void*, std::string*);
        auto execute = reinterpret_cast<ExecuteScriptFn>(
            vtable[kExecuteScriptSlot / sizeof(void*)]);
        if (execute == nullptr)
        {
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
                if (*reinterpret_cast<unsigned char*>(hostBytes + kUiHostClosingOffset) == 0)
                {
                    HWND candidate = *reinterpret_cast<HWND*>(
                        hostBytes + kUiHostWindowOffset);
                    void* browser = *reinterpret_cast<void**>(
                        hostBytes + kUiHostBrowserOffset);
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
            owner = *reinterpret_cast<HWND*>(
                static_cast<char*>(host) + kUiHostWindowOffset);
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
        if (data == nullptr)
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
     */
    bool IsWepDevice(const std::string& deviceId)
    {
        if (deviceId.empty())
        {
            return false;
        }

        std::string config;
        if (!ReadFileToBuffer(GetInstallDir() / L"config.json", config))
        {
            return false;
        }

        size_t pos = 0;
        while ((pos = config.find(deviceId, pos)) != std::string::npos)
        {
            const size_t windowStart = pos > 96 ? pos - 96 : 0;
            const std::string before = config.substr(windowStart, pos - windowStart);
            if (before.find("\"id\"") != std::string::npos)
            {
                const size_t nameKey = config.find("\"name\"", pos);
                if (nameKey != std::string::npos && nameKey - pos < 4096)
                {
                    const size_t colon = config.find(':', nameKey);
                    const size_t quote1 = colon == std::string::npos
                        ? std::string::npos : config.find('"', colon + 1);
                    const size_t quote2 = quote1 == std::string::npos
                        ? std::string::npos : config.find('"', quote1 + 1);
                    if (quote1 != std::string::npos && quote2 != std::string::npos)
                    {
                        const std::string name =
                            config.substr(quote1 + 1, quote2 - quote1 - 1);
                        if (StartsWithInsensitive(name, "[WEP]"))
                        {
                            return true;
                        }
                    }
                }
            }
            pos += deviceId.size();
        }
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
     * 参考 pkg2mpkg.py：
     * - 以电脑版 scene.pkg 为基础（保留音频与场景配置）
     * - 纹理/着色器在移动版尺寸不同时使用移动版
     * - project.json 使用移动版并修正 preview 指向动画 gif
     * - 优先使用电脑版 preview.gif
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

        for (const auto& entry : pkg.entries)
        {
            if (entry.path == "project.json" || entry.path == previewName)
            {
                continue; // 使用上面修复过的版本
            }

            const PkgEntry* mobile = FindPkgEntry(mpkg, entry.path.c_str());
            bool useMobile = false;
            if (mobile != nullptr && mobile->length != entry.length)
            {
                useMobile =
                    EndsWithInsensitive(entry.path.c_str(), entry.path.size(), ".tex") ||
                    EndsWithInsensitive(entry.path.c_str(), entry.path.size(), ".frag") ||
                    EndsWithInsensitive(entry.path.c_str(), entry.path.size(), ".vert");
            }

            if (useMobile)
            {
                output.push_back({entry.path, mpkg.EntryData(*mobile),
                                  static_cast<size_t>(mobile->length)});
            }
            else
            {
                output.push_back({entry.path, pkg.EntryData(entry),
                                  static_cast<size_t>(entry.length)});
            }
        }

        Log(L"mpkg merge: entries=" + std::to_wstring(output.size()) +
            L" preview=" + Utf8ToWide(previewName.c_str(), previewName.size()));
        return WriteMergedPkg(outputPath, "PKGM0020", output);
    }

    /**
     * 场景壁纸上传前：把原版生成的 mpkg 与电脑版 scene.pkg 合并成带音频的 mpkg，
     * 文件名加 WEP_ 前缀后再交给上传队列。
     */
    void TryConvertSceneMpkg(void* task)
    {
        const std::string fileName = ReadTaskString(task, kTaskFileOffset);
        if (fileName.empty() ||
            !EndsWithInsensitive(fileName.c_str(), fileName.size(), ".mpkg"))
        {
            return;
        }

        auto* source = reinterpret_cast<MsWString*>(
            static_cast<char*>(task) + kTaskSourceOffset);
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

        const std::string deviceId = ReadTaskString(task, 0);
        if (!IsWepDevice(deviceId))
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
        g_assignString(static_cast<char*>(task) + kTaskFileOffset,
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
            queue == static_cast<char*>(self) + kUploadQueueOffset)
        {
            TryConvertSceneMpkg(task);
        }

        if (self != nullptr && task != nullptr &&
            queue == static_cast<char*>(self) + kRequestQueueOffset)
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
                            static_cast<char*>(task) + kTaskFileOffset,
                            zipPath.c_str(), zipPath.size());

                        const __int64 result = g_originalQueuePush(
                            static_cast<char*>(self) + kUploadQueueOffset, task);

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

    bool CheckSupportedVersion()
    {
        wchar_t path[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0)
        {
            return false;
        }

        DWORD dummy = 0;
        const DWORD size = GetFileVersionInfoSizeW(path, &dummy);
        if (size == 0)
        {
            return false;
        }

        std::vector<BYTE> data(size);
        if (!GetFileVersionInfoW(path, 0, size, data.data()))
        {
            return false;
        }

        VS_FIXEDFILEINFO* info = nullptr;
        UINT length = 0;
        if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) ||
            info == nullptr)
        {
            return false;
        }

        // 2.8.0.42
        return info->dwFileVersionMS == 0x00020008u &&
               info->dwFileVersionLS == 0x0000002Au;
    }

    DWORD WINAPI InitThread(LPVOID)
    {
        g_logPath = (GetInstallDir() / L"we_web_hook.log").wstring();
        Log(L"================ WallpaperEnginePlus module loaded ================");
        Log(L"build=r12 pid=" + std::to_wstring(GetCurrentProcessId()));

        wchar_t modulePath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH) > 0)
        {
            Log(L"process=" + std::wstring(modulePath));
        }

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

        if (!CheckSupportedVersion())
        {
            Log(L"unsupported wallpaperui.exe version, skip (expect 2.8.0.42)");
            return 0;
        }
        Log(L"version check passed (2.8.0.42)");

        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        Log(L"module base=" + std::to_wstring(static_cast<unsigned long long>(base)));
        g_assignString = reinterpret_cast<AssignFn>(base + kAssignRva);
        g_kickWorker = reinterpret_cast<KickFn>(base + kKickRva);

        const MH_STATUS initStatus = MH_Initialize();
        if (initStatus != MH_OK)
        {
            Log(L"MH_Initialize failed status=" + std::to_wstring(static_cast<int>(initStatus)) +
                L" (the DLL may already be injected in this process; restart the browser window)");
            return 0;
        }

        const MH_STATUS handlerStatus = MH_CreateHook(
            reinterpret_cast<void*>(base + kHandlerRva),
            &HookHandler,
            reinterpret_cast<void**>(&g_originalHandler));
        const MH_STATUS queueStatus = MH_CreateHook(
            reinterpret_cast<void*>(base + kQueuePushRva),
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

        Log(L"hooks installed (build r13, rootScope web/mobile patch, detailed logs)");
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
