---
name: weplus-pc-adaptation
description: Adapt WallpaperEnginePlus to a new Wallpaper Engine PC build using REA/IDA RVA discovery, adaptation.json, runtime loading, version warning, build and verify. Use when asked 适配新版壁纸引擎 or WE 更新适配. Do not use for Android module work.
---

# WallpaperEnginePlus 电脑端版本适配

当 Steam 更新 Wallpaper Engine、`wallpaperui.exe` 版本变化时，按本流程重新定位 RVA/偏移并发布适配。目标产物：`adaptation.json` 新条目、可注入 DLL、更新后的脚本与 `dllinfo`。

## 0. 准备

确认目标版本与镜像基址：

```powershell
(Get-Item "H:\SteamLibrary\steamapps\common\wallpaper_engine\bin\wallpaperui.exe").VersionInfo.FileVersion
```

- ImageBase 固定为 `0x140000000`
- 注入进程判定仍看命令行 `-weuimain`；目标进程是带 `WPEhandlerBrowseWallpapers` 的 `wallpaperui.exe`
- 用 REA/IDA 打开该 exe，确认 `auto_analysis_ready` 与 `hexrays_ready`

REA 大输出会被持久化到 `c:\Users\<user>\.trae-cn\work\.trae\mcp-output\<id>.txt`，单行截断。用 PowerShell 解析外层 JSON、内层 `.text` JSON、`raw_result.observations[].result.code`，不要直接 Read 原文件。

## 1. 定位五个锚点

按依赖顺序做，前一个结果能缩小后一个的搜索范围。

### 1.1 handler（方法分发函数）

- 搜索字符串 `browseWallpaperObject`
- 找到注册该方法的函数（一串 `sub_140071800(..., "selectWallpaper")` 之类的调用）
- 其中会保存一个函数指针，例如 2.8.0.52 的 `sub_140021BF0` 里 `*(_QWORD *)&v56 = sub_140023500`
- 这个被保存的函数就是 handler，签名 `(self, method, args)`；`self` 即 UI 宿主

验证：handler 内部按 `"exportMobilePkg"`、`"requestMobileDeviceUpload"` 等字符串分发，并出现 `self + 2944` / `self + 2984`。

### 1.2 队列 push

在 handler 的导出/发送分支里找对 `self + 2944` 的调用：

```c
sub_1400447A0(a1: v4 + 2944, a2: Data)   // 2.8.0.52
++*(_DWORD *)(v4 + 2816)
```

被调函数即 queue push。worker 里对 `self + 2984` 的 push 应指向同一函数。

### 1.3 std::string::assign

从 handler 附近的 std::string 操作函数里找 MSVC `assign(const char*, size_t)`：

- 有 capacity 检查、`>= 0x1000` 时读堆头、`operator new`、`memcpy`、释放旧缓冲
- 2.8.0.52 为 `sub_14004CFA0`（旧版 0x4D0F0）

签名：`void*(__fastcall*)(void* str, const char* data, size_t length)`。

### 1.4 kick（唤醒上传 worker）

handler 在 push 后计数超过 1 时调用：

```c
sub_14003A9A0(a1: v4, a2: 1)   // 2.8.0.52
```

签名 `void(__fastcall*)(void* self, char visible)`。

### 1.5 UI 宿主全局（用于运行期执行 JS）

不要直接复用旧全局地址，数据段会移动。按类结构找：

1. 用 handler 找到所属类；找“析构”函数：它释放 `+2944`、`+2984` 并把 vtable 写回（`*(_QWORD*)a1 = &off_xxx`）
2. 对该 vtable 做 xrefs，找到构造函数（写 vtable 指针的函数）
3. 对构造函数做 xrefs，追到工厂函数；工厂里会有 `qword_xxx = constructor(operator new(N), ...)`
4. 该 `qword_xxx` 就是 UI 宿主全局；2.8.0.52 为 `qword_140BDC968`，对象大小 4592

在工厂里确认宿主布局：

```c
*(host + 328) = browserWrapper;   // CEF 对象（vtable +88 = ExecuteJavaScriptAsync）
*(host + 336) = Window;           // 主窗口 HWND
*(host + 513) == 0                // 未关闭
```

验证 JS 执行入口：取 browserWrapper 的 vtable，slot `+88` 应指向一个函数，其内部出现字符串 `ExecuteJavaScriptAsync`，签名 `(__int64 this, std::string*)`（2.8.0.52 为 `sub_14021F480`，主 vtable `off_140ADB790`）。

### 1.6 任务对象布局

找 handler 中创建上传任务的构造函数（对栈上任务对象做原地构造），确认字段：

- `+0/+32/+64` std::string
- `+96` std::wstring 源文件（网页 index.html / 场景 scene.pkg）
- `+128` std::string 标题
- `+160` std::string 文件路径
- 末尾 `+344` int，对象共 **352** 字节

2.8.0.52 构造函数 `sub_14001BF70` 与此完全一致。

## 2. 记录新版本数据

把结果整理成：

| 字段 | 含义 | 2.8.0.52 |
|---|---|---|
| handlerRva | 分发函数 | 0x23500 |
| queuePushRva | 队列 push | 0x447A0 |
| assignRva | std::string::assign | 0x4CFA0 |
| kickRva | 唤醒 worker | 0x3A9A0 |
| uiHostGlobalRva | UI 宿主全局 | 0xBDC968 |
| requestQueueOffset | 待转码队列 | 2944 |
| uploadQueueOffset | 上传队列 | 2984 |
| taskSourceOffset | 源文件 wstring | 96 |
| taskTitleOffset | 标题 | 128 |
| taskFileOffset | 文件路径 | 160 |

宿主内偏移（跨版本通常不变，仍需复核）：`uiHostBrowserOffset=328`、`uiHostWindowOffset=336`、`uiHostClosingOffset=513`、`executeScriptSlot=88`。

同时检查 `ui\dist\scripts\scripts.js` 中这些符号是否仍存在，避免 JS 补丁失效：
`canUploadWallpaperToMobileDevice`、`filterWallpapersForMobileDevice`、`callbackWallpaperAllMouse`、`ctxLabel`、`exportMobilePkg`、`requestMobileDeviceUpload`。

## 3. 更新 adaptation.json

文件放在 DLL 同目录，结构：

```json
{
  "latest": "2.8.0.52",
  "versions": {
    "2.8.0.52": {
      "handlerRva": "0x23500",
      "queuePushRva": "0x447A0",
      "assignRva": "0x4CFA0",
      "kickRva": "0x3A9A0",
      "uiHostGlobalRva": "0xBDC968",
      "executeScriptSlot": 88,
      "uiHostBrowserOffset": 328,
      "uiHostWindowOffset": 336,
      "uiHostClosingOffset": 513,
      "requestQueueOffset": 2944,
      "uploadQueueOffset": 2984,
      "taskSourceOffset": 96,
      "taskTitleOffset": 128,
      "taskFileOffset": 160
    }
  }
}
```

规则：

- RVA 用字符串 `"0x..."`，偏移用十进制数字；DLL 解析器两种都接受
- 保留旧版本条目，便于回滚与兼容
- `latest` 必须是当前最新适配版本；DLL 用它做版本告警比较

## 4. DLL 侧要求

- 从 **DLL 自身目录**读取（`GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, ...)` + `GetModuleFileNameW`），不是 exe 目录
- 无文件或当前版本无条目时：回退 `latest` 表；再失败用内置最新版默认值，日志 WARN，继续注入
- 注入后比较 `FileVersion`（格式 `a.b.c.d`）与 `latest`：不一致弹 `MessageBoxW` 警告，但**继续正常注入**
- 所有 RVA/偏移走运行期变量，不要在代码里留旧常量
- 使用宿主指针前做 `VirtualQuery` 可读性校验，避免适配数据错误导致崩溃
- 版本告警放在 hooks 安装完成之后，不阻塞注入流程

## 5. PowerShell 脚本

- 在线模式：每次运行都把 `adaptation.json` 下载到缓存 DLL 同目录（`<cwd>\WallpaperEnginePlus\`），失败仅 WARN，不中断注入
- `-L` 本地模式：把仓库根目录的 `adaptation.json` 复制到所选 DLL 旁边
- `-DllPath` 模式：假定适配文件已在 DLL 旁，脚本不复制
- 只下载 DLL 不下载适配文件会导致新版本 RVA 不生效，必须成对更新

## 6. 构建

```powershell
& "H:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe" `
  "H:\WallpaperEnginePlus\WallpaperEnginePlus\WallpaperEnginePlus.vcxproj" `
  /p:Configuration=Release /p:Platform=x64 `
  /p:OutDir="H:\WallpaperEnginePlus\WallpaperEnginePlus\bin\x64\Release_r14\" /m /v:m
```

- 工程只有 Debug/Release 配置，输出目录用 `OutDir` 覆盖
- 每次适配递增 rNN，构建后记录 DLL 大小与 SHA256
- 若 MSBuild 不在上述路径，查注册表 `HKLM\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall` 中的 `Visual Studio Community 2026` 安装位置

## 7. 验证与发布

本地验证（壁纸浏览窗口保持打开）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File "H:\WallpaperEnginePlus\WallpaperEnginePlus\WallpaperEnginePlus.ps1" -F -L
```

检查 `<WE 安装目录>\we_web_hook.log`：

- `wallpaperui version=<新版本>`
- `adaptation: ... source=exact`
- `hooks installed (build rNN, ...)`
- 版本等于 `latest` 时不应出现版本告警弹窗

服务器发布清单：

1. `adaptation.json` 上传到 `https://project.nxdyy.cn/WallpaperEnginePlus/adaptation.json`
2. 新版 DLL 上传，`dllinfo` 更新 `build`、`sha256`、`url`、`log`
3. 上传新版 `run.ps1`（脚本来源校验要求与线上逐字一致）
4. 提醒用户完全关闭并重新打开壁纸浏览窗口后再注入（MinHook 无法同进程二次初始化）

## 常见坑

- **.pdata 假 xref**：对函数做 xrefs 时，`0x140Bxxxxx`/`0x140BE5xxx` 里的“data”引用可能只是 RUNTIME_FUNCTION 记录，不是 vtable。真正的 vtable 在 `.rdata`，用文件字节转储确认（`scripts/pe_rva_dump.py`）
- **函数整体位移**：新版 .text 常见整体前移（如 -0x150），但 CEF 相关函数可能不同（如 -0x240），不要按固定差值硬套
- **数据段位移**：旧全局 RVA 在新版可能完全无效；必须重新走“析构 → 构造 → 工厂 → 全局”
- **虚表槽不变**：浏览器执行 JS 的槽位 `+88` 与 `std::string*` 参数约定在 CEF 版本未变时通常保持
- **任务布局稳定**：`+96/+128/+160`、352 字节在 2.8.0.42 → 2.8.0.52 未变，但每次仍用构造函数复核
- **scripts.js 符号**：WE 更新可能改 Angular 属性名；注入前先 grep 安装目录的 `ui\dist\scripts\scripts.js`
