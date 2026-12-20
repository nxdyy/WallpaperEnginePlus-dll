param(
    [switch]$L,
    [switch]$F,
    [string]$DllPath = "",
    [int]$ProcessId = 0,
    [string]$LogPath = ""
)

# WallpaperEnginePlus 注入脚本
# 只做一件事：把 WallpaperEnginePlus.dll 注入当前打开的壁纸浏览窗口。
# 不修改 scripts.js，不写注册表，不创建计划任务；关闭壁纸引擎后所有修改自然消失。
#
# 详细日志默认写入脚本同目录的 wep_inject.log，同时输出到控制台。
# -L  本地 DLL 模式（取 bin\x64\Release* 中最新的 DLL）
# -F  本地文件执行时跳过来源校验（在线模式不受影响）

$ErrorActionPreference = "Stop"

$AuthorInfoText = @"
本软件由哔哩哔哩up主电脑玩家叛军（uid：660595349）开发，软件完全免费。
软件开源网址：https://github.com/nxdyy/WallpaperEnginePlus/
软件下载地址：https://pan.nxdyy.cn/
作者主页：https://space.bilibili.com/660595349
作者网址：https://www.nxdyy.cn/
反馈bug请在github提交issues
"@

function Show-AuthorInfo {
    Write-Host ''
    Write-Host $AuthorInfoText -ForegroundColor Cyan
    try {
        if ($script:LogFile) {
            Add-Content -Path $script:LogFile -Value $AuthorInfoText -Encoding UTF8
        }
    } catch {
    }
    try {
        Add-Type -AssemblyName System.Windows.Forms -ErrorAction Stop
        [System.Windows.Forms.MessageBox]::Show(
            $AuthorInfoText,
            'WallpaperEnginePlus 作者说明',
            [System.Windows.Forms.MessageBoxButtons]::OK,
            [System.Windows.Forms.MessageBoxIcon]::Information) | Out-Null
    } catch {
        try {
            $shell = New-Object -ComObject WScript.Shell
            $shell.Popup($AuthorInfoText, 0, 'WallpaperEnginePlus 作者说明', 64) | Out-Null
        } catch {
        }
    }
}

function Show-ErrorPopup {
    param([string]$Message)
    try {
        Add-Type -AssemblyName System.Windows.Forms -ErrorAction Stop
        [System.Windows.Forms.MessageBox]::Show(
            $Message,
            'WallpaperEnginePlus 错误',
            [System.Windows.Forms.MessageBoxButtons]::OK,
            [System.Windows.Forms.MessageBoxIcon]::Error) | Out-Null
    } catch {
        try {
            $shell = New-Object -ComObject WScript.Shell
            $shell.Popup($Message, 0, 'WallpaperEnginePlus 错误', 16) | Out-Null
        } catch {
        }
    }
}

# 仅支持 64 位 Windows：32 位系统无法加载 64 位 DLL，也无法注入 64 位进程
if (-not [Environment]::Is64BitOperatingSystem) {
    Show-ErrorPopup "当前系统为 32 位 Windows，WallpaperEnginePlus 仅支持 64 位版本，无法注入。"
    exit 1
}

if (-not $LogPath) {
    $logBase = $PSScriptRoot
    if (-not $logBase) {
        $logBase = (Get-Location).Path
    }
    $LogPath = Join-Path $logBase 'wep_inject.log'
}

$OfficialScriptUrl = 'https://project.nxdyy.cn/WallpaperEnginePlus/run.ps1'
$AdaptationUrl = 'https://project.nxdyy.cn/WallpaperEnginePlus/adaptation.json'

# 注入 x64 进程必须使用 64 位 PowerShell，32 位环境自动重启为 64 位
if (-not [Environment]::Is64BitProcess) {
    $ps64 = Join-Path $env:SystemRoot 'Sysnative\WindowsPowerShell\v1.0\powershell.exe'
    if (-not (Test-Path $ps64)) {
        $ps64 = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    }

    $scriptPath = $PSCommandPath
    if (-not $scriptPath) {
        # 通过 irm ... | iex 在线运行：先下载脚本再交给 64 位 PowerShell
        $tempScript = Join-Path $env:TEMP 'WallpaperEnginePlus_run.ps1'
        try {
            [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
            Invoke-WebRequest -Uri $OfficialScriptUrl -OutFile $tempScript -UseBasicParsing -TimeoutSec 60
            $scriptPath = $tempScript
        } catch {
            Show-AuthorInfo
            throw "需要 64 位 PowerShell，且下载在线脚本失败: $($_.Exception.Message)"
        }
    }

    $line = '-NoProfile -ExecutionPolicy Bypass -File "' + $scriptPath + '"'
    if ($L) { $line += ' -L' }
    if ($F) { $line += ' -F' }
    if ($DllPath) { $line += ' -DllPath "' + $DllPath + '"' }
    if ($ProcessId -ne 0) { $line += ' -ProcessId ' + $ProcessId }
    $line += ' -LogPath "' + $LogPath + '"'
    try {
        Start-Process -FilePath $ps64 -ArgumentList $line -WorkingDirectory (Get-Location).Path -Wait
    } catch {
        Show-AuthorInfo
        throw
    }
    return
}

try {

$script:LogFile = $LogPath
$script:ErrorShown = $false

function Write-Log {
    param(
        [string]$Message,
        [string]$Level = 'INFO'
    )
    $line = '[' + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss.fff') + '] [' + $Level + '] ' + $Message

    # 控制台按级别着色；日志文件保持纯文本
    $color = 'White'
    switch ($Level) {
        'STEP' { $color = 'Cyan' }
        'SUCCESS' { $color = 'Green' }
        'WARN' { $color = 'Yellow' }
        'ERROR' { $color = 'Red' }
        'DEBUG' { $color = 'DarkGray' }
    }
    Write-Host $line -ForegroundColor $color

    try {
        Add-Content -Path $script:LogFile -Value $line -Encoding UTF8
    } catch {
    }
}

function Get-Win32Message {
    param([int]$Code)
    if ($Code -eq 0) { return 'success' }
    try {
        return (New-Object System.ComponentModel.Win32Exception($Code)).Message
    } catch {
        return ''
    }
}

# 强制按 UTF-8 解析服务端 JSON，避免 nginx 未声明 charset 时中文乱码
function Get-RemoteJson {
    param([string]$Url)

    $response = Invoke-WebRequest -Uri $Url -UseBasicParsing -TimeoutSec 20
    $text = $response.Content
    try {
        if ($response.RawContentStream) {
            $response.RawContentStream.Position = 0
            $reader = New-Object System.IO.StreamReader(
                $response.RawContentStream, [Text.Encoding]::UTF8)
            $text = $reader.ReadToEnd()
            $reader.Dispose()
        }
    } catch {
    }
    $text = $text.TrimStart([char]0xFEFF)
    return ($text | ConvertFrom-Json)
}

# 统一换行/BOM，便于与官方脚本逐字比较
function Get-NormalizedScriptText {
    param([string]$Text)
    if ($null -eq $Text) { return '' }
    $Text = $Text.TrimStart([char]0xFEFF)
    $Text = $Text -replace "`r`n", "`n" -replace "`r", "`n"
    return $Text.TrimEnd()
}

# 计算字节内容的 SHA256（大写十六进制），用于校验下载到的适配文件
function Get-BytesSha256 {
    param([byte[]]$Bytes)
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $hash = $sha.ComputeHash($Bytes)
        return ([BitConverter]::ToString($hash) -replace '-', '').ToUpperInvariant()
    } finally {
        $sha.Dispose()
    }
}

# 适配文件结构校验：必须是可解析的 JSON，并包含非空的 versions 表
function Test-AdaptationJson {
    param([byte[]]$Bytes)
    try {
        $text = [Text.Encoding]::UTF8.GetString($Bytes).TrimStart([char]0xFEFF)
        if (-not $text.Trim()) { return '内容为空' }
        $obj = $text | ConvertFrom-Json
        if ($null -eq $obj) { return 'JSON 解析结果为空' }
        if ($null -eq $obj.versions) { return '缺少 versions 字段' }
        $versionNames = @($obj.versions.PSObject.Properties.Name)
        if ($versionNames.Count -eq 0) { return 'versions 中没有版本条目' }
        return ''
    } catch {
        return ('JSON 解析失败: ' + $_.Exception.Message)
    }
}

# 下载适配文件到 DLL 同目录，并用 dllinfo 的 asha256 + JSON 结构做双重校验；
# 校验失败时不覆盖已有文件（DLL 会回退到已有文件或内置适配数据）
function Update-AdaptationFile {
    param(
        [string]$Directory,
        [string]$ExpectedHash = ''
    )

    if (-not (Test-Path $Directory)) {
        New-Item -ItemType Directory -Force -Path $Directory | Out-Null
    }

    $target = Join-Path $Directory 'adaptation.json'

    # 已有文件先与服务器声明的 asha256 比对，一致则无需重复下载
    if ((Test-Path $target) -and $ExpectedHash) {
        try {
            $existingHash = Get-BytesSha256 -Bytes ([IO.File]::ReadAllBytes($target))
            Write-Log ("本地适配文件 sha256={0}" -f $existingHash)
            if ($existingHash -ieq $ExpectedHash) {
                Write-Log '本地适配文件与服务器一致，无需更新' 'SUCCESS'
                return
            }
            Write-Log '本地适配文件与服务器不一致，准备重新下载' 'WARN'
        } catch {
            Write-Log ("读取本地适配文件失败: " + $_.Exception.Message) 'WARN'
        }
    }

    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $bytes = (New-Object Net.WebClient).DownloadData($AdaptationUrl)
        if ($null -eq $bytes -or $bytes.Length -lt 2) {
            throw '服务器返回空内容'
        }

        $newHash = Get-BytesSha256 -Bytes $bytes
        Write-Log ("下载适配文件 sha256={0}（{1} 字节）" -f $newHash, $bytes.Length)

        if ($ExpectedHash) {
            if ($newHash -ine $ExpectedHash) {
                throw ("SHA256 校验失败：期望 {0}，实际 {1}" -f $ExpectedHash, $newHash)
            }
            Write-Log '适配文件 SHA256 校验通过' 'SUCCESS'
        } else {
            Write-Log '未启用 asha256 校验，仅做结构校验' 'WARN'
        }

        $structureError = Test-AdaptationJson -Bytes $bytes
        if ($structureError) {
            throw ('结构校验失败: ' + $structureError)
        }
        Write-Log '适配文件结构校验通过' 'SUCCESS'

        [IO.File]::WriteAllBytes($target, $bytes)
        Write-Log ("适配文件已更新: {0}（{1} 字节）" -f $target, $bytes.Length) 'SUCCESS'
    } catch {
        Write-Log ("更新 adaptation.json 失败: " + $_.Exception.Message) 'ERROR'
        if (Test-Path $target) {
            try {
                $keepError = Test-AdaptationJson -Bytes ([IO.File]::ReadAllBytes($target))
            } catch {
                $keepError = $_.Exception.Message
            }
            if ($keepError) {
                Write-Log ('现有 adaptation.json 校验也未通过（{0}），DLL 会回退到内置适配数据' -f $keepError) 'ERROR'
            } else {
                Write-Log '已丢弃未通过校验的下载内容，继续使用现有 adaptation.json' 'WARN'
            }
        } else {
            Write-Log '将使用 DLL 内置的默认适配数据' 'WARN'
        }
    }
}

Write-Log '============================================================' 'STEP'
Write-Log 'WallpaperEnginePlus 注入脚本启动' 'STEP'
Write-Log ("PowerShell 版本={0} 64位={1} 用户={2}" -f $PSVersionTable.PSVersion, [Environment]::Is64BitProcess, $env:USERNAME)

# 来源校验：只允许与 project.nxdyy.cn 官方 run.ps1 一致的脚本执行
# -F：本地文件执行时跳过校验（在线模式不受影响）
if ($F -and $PSCommandPath) {
    Write-Log '已使用 -F 跳过本地脚本来源校验（在线模式仍会校验）' 'WARN'
} else {
    Write-Log '校验脚本来源（project.nxdyy.cn）' 'STEP'
    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $webClient = New-Object System.Net.WebClient
        $officialBytes = $webClient.DownloadData($OfficialScriptUrl)
    } catch {
        Write-Log ('无法下载官方脚本进行校验，拒绝执行: ' + $_.Exception.Message) 'ERROR'
        throw "无法下载官方脚本进行校验，已拒绝执行: $($_.Exception.Message)"
    }
    $officialText = Get-NormalizedScriptText ([Text.Encoding]::UTF8.GetString($officialBytes))

    if ($PSCommandPath) {
        try {
            $localBytes = [IO.File]::ReadAllBytes($PSCommandPath)
        } catch {
            Write-Log ('读取本地脚本失败，拒绝执行: ' + $_.Exception.Message) 'ERROR'
            throw "读取本地脚本失败，已拒绝执行: $($_.Exception.Message)"
        }
        $localText = Get-NormalizedScriptText ([Text.Encoding]::UTF8.GetString($localBytes))
        if ($localText -cne $officialText) {
            Write-Log ('脚本内容与官方 run.ps1 不一致，拒绝执行: ' + $PSCommandPath) 'ERROR'
            Write-Log '请使用官方在线命令运行，或先把当前脚本上传到 project.nxdyy.cn。' 'ERROR'
            throw '脚本来源校验失败，已拒绝执行。'
        }
        Write-Log '脚本来源校验通过：本地脚本与官方 run.ps1 完全一致' 'SUCCESS'
    } else {
        Write-Log '脚本通过在线方式执行（iex），官方地址可访问' 'SUCCESS'
    }
}

try {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $isAdmin = ([Security.Principal.WindowsPrincipal]$identity).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
    Write-Log ("管理员权限={0} 会话ID={1}" -f $isAdmin, (Get-Process -Id $PID).SessionId)
} catch {
}

# 解析 DLL：
#   -L            本地模式（取 bin\x64\Release* 中最新的 DLL）
#   不带 -L       在线模式（请求 dllinfo，校验/更新终端路径下 WallpaperEnginePlus\WallpaperEnginePlus.dll）
$onlineMode = (-not $L) -and (-not $DllPath)
if ($onlineMode) {
    Write-Log '运行模式=在线（自动检查 DLL 更新）' 'STEP'
    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    } catch {
    }

    $cacheDir = Join-Path (Get-Location).Path 'WallpaperEnginePlus'
    $cacheDll = Join-Path $cacheDir 'WallpaperEnginePlus.dll'
    $infoUrl = 'https://project.nxdyy.cn/WallpaperEnginePlus/dllinfo'
    $info = $null
    $adaptHash = ''

    Write-Log ("请求 {0}" -f $infoUrl)
    try {
        $info = Get-RemoteJson -Url $infoUrl

        # 容忍 dllinfo 中的多余字符（例如 URL 两侧误加的反引号/引号/空格）
        $trimChars = [char[]]@([char]32, [char]9, [char]96, [char]34, [char]39)
        if ($info.build) { $info.build = ([string]$info.build).Trim($trimChars) }
        if ($info.sha256) { $info.sha256 = ([string]$info.sha256).Trim($trimChars) }
        if ($info.url) { $info.url = ([string]$info.url).Trim($trimChars) }
        if ($info.asha256) {
            $adaptHash = ([string]$info.asha256).Trim($trimChars)
            # asha256 与 DLL 的 sha256 相同通常是服务端把两个值写重了，
            # 此时强制校验会让适配文件永远无法更新，退化为只做结构校验
            if ([string]$info.sha256 -and ($adaptHash -ieq [string]$info.sha256)) {
                Write-Log 'asha256 与 DLL 的 sha256 相同，疑似服务端配置错误，本次跳过哈希校验' 'WARN'
                $adaptHash = ''
            }
        }

        Write-Log ("服务端 build={0}" -f $info.build)
        Write-Log ("服务端 sha256={0}" -f $info.sha256)
        if ($adaptHash) {
            Write-Log ("服务端 asha256={0}" -f $adaptHash)
        } else {
            Write-Log '适配文件本次只做结构校验（无有效 asha256）' 'WARN'
        }
        Write-Log ("服务端 url={0}" -f $info.url)

        # 每次运行都显示更新日志（无论是否需要更新）
        if ($info.log) {
            Write-Log ("---------------- build {0} 更新日志 ----------------" -f $info.build) 'STEP'
            $logLines = ([string]$info.log) -split "`r?`n"
            foreach ($logLine in $logLines) {
                if ($logLine.Trim().Length -gt 0) {
                    Write-Log ("  " + $logLine)
                }
            }
            Write-Log '----------------------------------------------------' 'STEP'
        }
    } catch {
        Write-Log ("请求 dllinfo 失败: " + $_.Exception.Message) 'ERROR'
        if (Test-Path $cacheDll) {
            Write-Log '无法连接服务器，使用已缓存的 DLL' 'WARN'
            $DllPath = $cacheDll
        } else {
            throw "无法获取 DLL 信息且本地没有缓存: $($_.Exception.Message)"
        }
    }

    if (-not $DllPath) {
        if (-not $info -or -not $info.sha256 -or -not $info.url) {
            throw 'dllinfo 缺少 sha256 或 url 字段。'
        }

        if (-not (Test-Path $cacheDir)) {
            New-Item -ItemType Directory -Force -Path $cacheDir | Out-Null
            Write-Log ("已创建缓存目录: {0}" -f $cacheDir)
        }

        $needDownload = $true
        if (Test-Path $cacheDll) {
            $localHash = (Get-FileHash $cacheDll -Algorithm SHA256).Hash
            Write-Log ("本地缓存 sha256={0}" -f $localHash)
            if ($localHash -ieq [string]$info.sha256) {
                Write-Log ("本地 DLL 与服务器一致（build {0}），直接使用" -f $info.build) 'SUCCESS'
                $needDownload = $false
                $DllPath = $cacheDll
            } else {
                Write-Log '本地 DLL 与服务器不一致，准备更新' 'WARN'
            }
        } else {
            Write-Log '本地没有缓存 DLL，准备下载'
        }

        if ($needDownload) {
            $tempDll = $cacheDll + '.download'
            if (Test-Path $tempDll) {
                Remove-Item $tempDll -Force -ErrorAction SilentlyContinue
            }

            try {
                Write-Log ("下载 {0}" -f $info.url) 'STEP'
                Invoke-WebRequest -Uri $info.url -OutFile $tempDll -UseBasicParsing -TimeoutSec 300
            } catch {
                Write-Log ("下载失败: " + $_.Exception.Message) 'ERROR'
                if (Test-Path $cacheDll) {
                    Write-Log '下载失败，退回使用本地缓存 DLL' 'WARN'
                    $DllPath = $cacheDll
                } else {
                    throw "下载 DLL 失败: $($_.Exception.Message)"
                }
            }

            if (-not $DllPath) {
                $newHash = (Get-FileHash $tempDll -Algorithm SHA256).Hash
                Write-Log ("下载文件 sha256={0}" -f $newHash)
                if ($newHash -ine [string]$info.sha256) {
                    Remove-Item $tempDll -Force -ErrorAction SilentlyContinue
                    throw '下载的 DLL SHA256 与服务器信息不一致，已取消注入。'
                }
                Move-Item -Path $tempDll -Destination $cacheDll -Force
                $DllPath = $cacheDll
                Write-Log ("DLL 已更新到 build {0}: {1}" -f $info.build, $cacheDll) 'SUCCESS'
            }
        }
    }

    # 每次运行都同步并校验适配文件；DLL 注入时从自身目录读取
    Update-AdaptationFile -Directory $cacheDir -ExpectedHash $adaptHash
} elseif (-not $DllPath) {
    Write-Log '运行模式=本地（-L）' 'STEP'
    $releaseDirs = Get-ChildItem (Join-Path $PSScriptRoot 'bin\x64') -Directory -Filter 'Release*' -ErrorAction SilentlyContinue
    $candidates = @()
    foreach ($dir in $releaseDirs) {
        $candidate = Join-Path $dir.FullName 'WallpaperEnginePlus.dll'
        if (Test-Path $candidate) {
            $candidates += Get-Item $candidate
        }
    }
    if ($candidates.Count -eq 0) {
        Write-Log "没有找到已编译的 WallpaperEnginePlus.dll（bin\x64\Release*\）" 'ERROR'
        throw "没有找到已编译的 WallpaperEnginePlus.dll（bin\x64\Release*\），请先编译或使用 -DllPath 指定。"
    }
    $DllPath = ($candidates | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName

    # 本地模式：把仓库里的 adaptation.json 放到 DLL 旁边供注入时读取
    $scriptAdaptation = Join-Path $PSScriptRoot 'adaptation.json'
    if (Test-Path $scriptAdaptation) {
        $targetAdaptation = Join-Path (Split-Path $DllPath -Parent) 'adaptation.json'
        try {
            Copy-Item -Path $scriptAdaptation -Destination $targetAdaptation -Force
            Write-Log ("适配文件已复制到 DLL 目录: {0}" -f $targetAdaptation)
        } catch {
            Write-Log ("复制 adaptation.json 失败: " + $_.Exception.Message) 'WARN'
        }
    } else {
        Write-Log '未找到 adaptation.json，DLL 将使用内置默认适配数据' 'WARN'
    }
} else {
    Write-Log '运行模式=本地（-DllPath 指定）' 'STEP'
}

if (-not (Test-Path $DllPath)) {
    Write-Log "找不到 DLL: $DllPath" 'ERROR'
    throw "找不到 DLL: $DllPath"
}
$DllPath = (Resolve-Path $DllPath).Path

try {
    $dllInfo = Get-Item $DllPath
    $dllHash = (Get-FileHash $DllPath -Algorithm SHA256).Hash
    Write-Log ("DLL 路径={0}" -f $dllInfo.FullName)
    Write-Log ("DLL 大小={0} 字节 修改时间={1}" -f $dllInfo.Length, $dllInfo.LastWriteTime)
    Write-Log ("DLL SHA256={0}" -f $dllHash)
} catch {
    Write-Log ("读取 DLL 信息失败: " + $_.Exception.Message) 'WARN'
}

# 类型名带版本后缀：同一 PowerShell 会话里重复运行（iex）时，旧的同名类型
# 会一直留在内存中且缺少新方法，修改此 C# 类时需同步递增后缀数字
if (-not ("WallpaperEnginePlusInjector2" -as [type])) {
    Add-Type @"
using System;
using System.Runtime.InteropServices;

public static class WallpaperEnginePlusInjector2
{
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr OpenProcess(uint access, bool inheritHandle, int processId);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool IsWow64Process(IntPtr process, out bool wow64Process);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr VirtualAllocEx(IntPtr process, IntPtr address, UIntPtr size, uint allocationType, uint protect);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool WriteProcessMemory(IntPtr process, IntPtr address, byte[] buffer, UIntPtr size, out UIntPtr written);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr CreateRemoteThread(IntPtr process, IntPtr attributes, UIntPtr stackSize, IntPtr startAddress, IntPtr parameter, uint flags, out uint threadId);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr GetProcAddress(IntPtr module, string name);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr GetModuleHandle(string name);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern uint WaitForSingleObject(IntPtr handle, uint milliseconds);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetExitCodeThread(IntPtr thread, out uint exitCode);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool CloseHandle(IntPtr handle);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool VirtualFreeEx(IntPtr process, IntPtr address, UIntPtr size, uint freeType);
}
"@
}

# 判断目标进程是否为 64 位（调用前已确保系统为 64 位，WOW64 进程即 32 位）
function Test-ProcessIs64Bit {
    param([int]$TargetProcessId)

    $handle = [WallpaperEnginePlusInjector2]::OpenProcess(0x1000, $false, $TargetProcessId)
    if ($handle -eq [IntPtr]::Zero) {
        $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        Write-Log ("检测目标进程位数失败 PID={0} OpenProcess 错误码={1} ({2})" -f `
            $TargetProcessId, $code, (Get-Win32Message $code)) 'WARN'
        return $null
    }
    try {
        $wow64 = $false
        if (-not [WallpaperEnginePlusInjector2]::IsWow64Process($handle, [ref]$wow64)) {
            $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            Write-Log ("检测目标进程位数失败 PID={0} IsWow64Process 错误码={1} ({2})" -f `
                $TargetProcessId, $code, (Get-Win32Message $code)) 'WARN'
            return $null
        }
        return (-not $wow64)
    } finally {
        [WallpaperEnginePlusInjector2]::CloseHandle($handle) | Out-Null
    }
}

function Test-DllLoaded {
    param([int]$TargetProcessId, [string]$Path)

    try {
        $process = Get-Process -Id $TargetProcessId -ErrorAction Stop
        foreach ($module in $process.Modules) {
            if ($module.FileName -and
                [string]::Equals($module.FileName, $Path, [StringComparison]::OrdinalIgnoreCase)) {
                return $true
            }
        }
    } catch {
        Write-Log ("枚举目标模块失败 PID={0}: {1}" -f $TargetProcessId, $_.Exception.Message) 'WARN'
    }
    return $false
}

function Invoke-InjectDll {
    param([int]$TargetProcessId, [string]$Path)

    Write-Log ("开始注入 PID={0} DLL={1}" -f $TargetProcessId, $Path)

    $processHandle = [WallpaperEnginePlusInjector2]::OpenProcess(0x1F0FFF, $false, $TargetProcessId)
    if ($processHandle -eq [IntPtr]::Zero) {
        $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        Write-Log ("OpenProcess 失败 PID={0} 错误码={1} ({2})" -f `
            $TargetProcessId, $code, (Get-Win32Message $code)) 'ERROR'
        return $false
    }
    Write-Log ("OpenProcess 成功 PID={0} handle=0x{1:X}" -f $TargetProcessId, $processHandle.ToInt64())

    try {
        $pathBytes = [Text.Encoding]::Unicode.GetBytes($Path + [char]0)
        $pathSize = [UIntPtr]::new([uint64]$pathBytes.Length)
        Write-Log ("准备写入远程进程的 DLL 路径字节数={0}" -f $pathBytes.Length)

        $remoteMemory = [WallpaperEnginePlusInjector2]::VirtualAllocEx(
            $processHandle, [IntPtr]::Zero, $pathSize, 0x3000, 0x04)
        if ($remoteMemory -eq [IntPtr]::Zero) {
            $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            Write-Log ("VirtualAllocEx 失败 错误码={0} ({1})" -f $code, (Get-Win32Message $code)) 'ERROR'
            return $false
        }
        Write-Log ("VirtualAllocEx 成功 远程地址=0x{0:X}" -f $remoteMemory.ToInt64())

        $written = [UIntPtr]::Zero
        if (-not [WallpaperEnginePlusInjector2]::WriteProcessMemory(
                $processHandle, $remoteMemory, $pathBytes, $pathSize, [ref]$written)) {
            $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            Write-Log ("WriteProcessMemory 失败 错误码={0} ({1})" -f $code, (Get-Win32Message $code)) 'ERROR'
            return $false
        }
        Write-Log ("WriteProcessMemory 成功 写入={0} 字节" -f $written.ToUInt64())

        $kernel32 = [WallpaperEnginePlusInjector2]::GetModuleHandle("kernel32.dll")
        $loadLibrary = [WallpaperEnginePlusInjector2]::GetProcAddress($kernel32, "LoadLibraryW")
        if ($loadLibrary -eq [IntPtr]::Zero) {
            $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            Write-Log ("GetProcAddress(LoadLibraryW) 失败 错误码={0} ({1})" -f $code, (Get-Win32Message $code)) 'ERROR'
            return $false
        }
        Write-Log ("LoadLibraryW 地址=0x{0:X}" -f $loadLibrary.ToInt64())

        $threadId = 0
        $threadHandle = [WallpaperEnginePlusInjector2]::CreateRemoteThread(
            $processHandle, [IntPtr]::Zero, [UIntPtr]::Zero, $loadLibrary,
            $remoteMemory, 0, [ref]$threadId)
        if ($threadHandle -eq [IntPtr]::Zero) {
            $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            Write-Log ("CreateRemoteThread 失败 错误码={0} ({1})" -f $code, (Get-Win32Message $code)) 'ERROR'
            return $false
        }
        Write-Log ("CreateRemoteThread 成功 线程ID={0}" -f $threadId)

        $waitResult = [WallpaperEnginePlusInjector2]::WaitForSingleObject($threadHandle, 15000)
        Write-Log ("等待远程线程结束 结果=0x{0:X} (0=成功 0x102=超时)" -f $waitResult)

        $exitCode = [uint32]0
        if ([WallpaperEnginePlusInjector2]::GetExitCodeThread($threadHandle, [ref]$exitCode)) {
            Write-Log ("LoadLibraryW 返回值=0x{0:X}" -f $exitCode)
            if ($exitCode -eq 0) {
                Write-Log 'LoadLibraryW 返回 0，DLL 可能在目标进程中加载失败（架构不匹配或路径不可访问）' 'ERROR'
            }
        } else {
            $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            Write-Log ("GetExitCodeThread 失败 错误码={0} ({1})" -f $code, (Get-Win32Message $code)) 'WARN'
        }

        [WallpaperEnginePlusInjector2]::CloseHandle($threadHandle) | Out-Null
        $freed = [WallpaperEnginePlusInjector2]::VirtualFreeEx(
            $processHandle, $remoteMemory, [UIntPtr]::Zero, 0x8000)
        Write-Log ("VirtualFreeEx 结果={0}" -f $freed)

        return ($waitResult -eq 0 -and $exitCode -ne 0)
    } finally {
        [WallpaperEnginePlusInjector2]::CloseHandle($processHandle) | Out-Null
        Write-Log ("已关闭进程句柄 PID={0}" -f $TargetProcessId)
    }
}

function Show-NewDllLog {
    param([string]$ProcessPath, [int]$BeforeCount)

    if (-not $ProcessPath) { return }
    try {
        $weRoot = Split-Path (Split-Path $ProcessPath -Parent) -Parent
        $dllLog = Join-Path $weRoot 'we_web_hook.log'
        if (-not (Test-Path $dllLog)) {
            Write-Log ("未找到 DLL 日志: {0}" -f $dllLog) 'WARN'
            return
        }
        $lines = @(Get-Content $dllLog -ErrorAction SilentlyContinue)
        $newCount = [Math]::Max(0, $lines.Count - $BeforeCount)
        Write-Log ("DLL 日志={0} 新增行数={1}" -f $dllLog, $newCount)
        if ($newCount -gt 0) {
            $lines | Select-Object -Skip $BeforeCount | ForEach-Object {
                Write-Log ("  " + $_)
            }
        } else {
            Write-Log 'DLL 没有写入新日志：可能版本不匹配、DLL 已被加载过，或进程刚启动还没初始化。' 'WARN'
        }
    } catch {
        Write-Log ("读取 DLL 日志失败: " + $_.Exception.Message) 'WARN'
    }
}

# 目标：壁纸浏览窗口（带 WPEhandlerBrowseWallpapers 的 wallpaperui.exe）
$targets = @()
if ($ProcessId -ne 0) {
    $process = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
    if ($process) {
        $targets += $process
        Write-Log ("使用指定的 PID={0} 路径={1}" -f $ProcessId, $process.Path)
    } else {
        Write-Log ("指定的 PID={0} 不存在" -f $ProcessId) 'ERROR'
    }
} else {
    Write-Log '开始查找 wallpaperui.exe 浏览窗口进程' 'STEP'
    $processes = Get-CimInstance Win32_Process -Filter "Name='wallpaperui.exe'" -ErrorAction SilentlyContinue
    Write-Log ("wallpaperui.exe 进程数量={0}" -f @($processes).Count)
    foreach ($process in $processes) {
        $command = $process.CommandLine
        $isMain = $command -and ($command -match '-weuimain')
        $isBrowse = $command -and
            ($command.IndexOf('WPEhandlerBrowseWallpapers', [StringComparison]::OrdinalIgnoreCase) -ge 0)
        $shortCommand = $command
        if ($shortCommand -and $shortCommand.Length -gt 300) {
            $shortCommand = $shortCommand.Substring(0, 300) + '...'
        }
        Write-Log ("候选 PID={0} weuimain={1} browse={2} 命令行={3}" -f `
            $process.ProcessId, $isMain, $isBrowse, $shortCommand)
        if ($isMain -and $isBrowse) {
            $targets += $process
        }
    }
}

if ($targets.Count -eq 0) {
    Write-Log '没有找到壁纸浏览窗口' 'ERROR'
    throw "没有找到壁纸浏览窗口，请先打开 Wallpaper Engine 的壁纸浏览界面。"
}

Write-Log ("待注入目标数量={0}" -f $targets.Count)
$success = 0
foreach ($target in $targets) {
    $targetId = [int]$target.ProcessId
    $processPath = ''
    try {
        $processPath = (Get-Process -Id $targetId -ErrorAction Stop).Path
        Write-Log ("目标 PID={0} 路径={1}" -f $targetId, $processPath)
    } catch {
        Write-Log ("读取目标路径失败 PID={0}: {1}" -f $targetId, $_.Exception.Message) 'WARN'
    }

    $targetIs64Bit = Test-ProcessIs64Bit -TargetProcessId $targetId
    if ($targetIs64Bit -eq $false) {
        $message = "检测到当前 Wallpaper Engine 为 32 位版本（PID=$targetId），WallpaperEnginePlus 仅支持 64 位版本，已取消注入。"
        Write-Log $message 'ERROR'
        Show-ErrorPopup ($message + "`n`n请更新或切换到 64 位版 Wallpaper Engine 后重试。")
        $script:ErrorShown = $true
        throw $message
    }

    if (Test-DllLoaded -TargetProcessId $targetId -Path $DllPath) {
        Write-Log ("PID={0} 已加载该 DLL，跳过重复注入；如需新版本请完全关闭并重新打开浏览窗口。" -f $targetId) 'WARN'
        $success++
        continue
    }

    $beforeCount = 0
    try {
        $weRoot = Split-Path (Split-Path $processPath -Parent) -Parent
        $dllLog = Join-Path $weRoot 'we_web_hook.log'
        if (Test-Path $dllLog) {
            $beforeCount = @(Get-Content $dllLog -ErrorAction SilentlyContinue).Count
            Write-Log ("注入前 DLL 日志行数={0}" -f $beforeCount)
        }
    } catch {
    }

    if (Invoke-InjectDll -TargetProcessId $targetId -Path $DllPath) {
        Write-Log ("PID={0} 注入成功" -f $targetId) 'SUCCESS'
        Start-Sleep -Milliseconds 800
        Show-NewDllLog -ProcessPath $processPath -BeforeCount $beforeCount
        $success++
    } else {
        Write-Log ("PID={0} 注入失败" -f $targetId) 'ERROR'
    }
}

if ($success -eq $targets.Count) {
    Write-Log ("完成：成功={0} 总数={1}" -f $success, $targets.Count) 'SUCCESS'
} else {
    Write-Log ("完成：成功={0} 总数={1}" -f $success, $targets.Count) 'WARN'
}
if ($success -eq 0) {
    Write-Log '全部注入失败。若之前注入过旧版本，请完全关闭壁纸浏览窗口后重新打开再运行本脚本。' 'ERROR'
    throw "注入失败。若之前注入过旧版本，请完全关闭壁纸浏览窗口后重新打开再运行本脚本。"
}

Write-Log ("详细日志: {0}" -f $script:LogFile) 'STEP'
Write-Log '注入完成。关闭壁纸引擎后，所有修改会随进程一起消失。' 'SUCCESS'

} finally {
    # 无论注入成功还是失败，结束时都显示作者说明（已弹出错误提示时不再重复弹窗）
    if (-not $script:ErrorShown) {
        Show-AuthorInfo
    }
}
