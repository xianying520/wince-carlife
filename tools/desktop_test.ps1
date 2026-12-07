# 桌面 Windows 联调：一条命令把「手机 → USB → 电脑上出画面」跑起来
#
# 用法（在 PowerShell 里）：
#     powershell -ExecutionPolicy Bypass -File tools\desktop_test.ps1
#     powershell -ExecutionPolicy Bypass -File tools\desktop_test.ps1 -Fake
#
# -Fake 不接手机，改用本机假手机（tools\fake_phone_8848.py），
#       用来先把「解码 → 上屏 → 触摸」这条链验通（没有手机也能跑）。
#
# 正式流程做四件事：
#   1) 找 adb.exe（参数 -Adb、环境变量 ADB、PATH、几个常见目录）
#   2) 等手机被认到（手机要开「USB 调试」并在弹窗点「允许」）
#   3) adb forward tcp:8848 tcp:8848  ← 把手机的 8848 搬到本机
#   4) 启动 CarModeLiteDesktop.exe，按 Esc 退出，退出时自动收掉转发
#
# 为什么要 adb forward：手机端 App 把画面挂在【手机自己的】127.0.0.1:8848 上，
# 电脑直接连手机 IP 连不到（也没网）。adb forward 把这条本地端口通过 USB 搬到
# 电脑上 —— 正是车机里我们自己实现的 ADB host 在做的事。桌面版借 adb.exe 走
# 同一条路，所以这里验证的就是车机上要用的那套数据通路。

param(
    [string]$Adb = "",
    [int]$Port = 8848,
    [string]$Exe = "",
    [switch]$Fake
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Split-Path -Parent $scriptDir
# 也支持「把 exe + 假手机 + 本脚本放在同一个文件夹」的绿色包：
# 那种情况下假手机就在脚本旁边，根目录应该按脚本所在目录算。
if (-not (Test-Path (Join-Path $root "tools\fake_phone_8848.py")) -and
    (Test-Path (Join-Path $scriptDir "fake_phone_8848.py"))) {
    $root = $scriptDir
}

function Find-Adb {
    if ($Adb -and (Test-Path $Adb)) { return (Resolve-Path $Adb).Path }
    if ($env:ADB -and (Test-Path $env:ADB)) { return (Resolve-Path $env:ADB).Path }
    foreach ($p in @(
        (Join-Path $root "platform-tools\adb.exe"),
        "D:\deepseek\platform-tools\platform-tools\adb.exe",
        "C:\platform-tools\adb.exe"
    )) { if (Test-Path $p) { return $p } }
    $c = Get-Command adb.exe -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    return $null
}

function Find-Exe {
    if ($Exe -and (Test-Path $Exe)) { return (Resolve-Path $Exe).Path }
    foreach ($p in @(
        (Join-Path $scriptDir "CarModeLiteDesktop.exe"),   # 绿色包：exe 和脚本同目录
        (Join-Path $root "build\CarModeLiteDesktop.exe"),
        (Join-Path $root "dist\CarModeLiteDesktop.exe"),
        "D:\deepseek\dist\desktop\CarModeLiteDesktop.exe"
    )) { if (Test-Path $p) { return (Resolve-Path $p).Path } }
    return $null
}

function Find-FakePhone {
    foreach ($p in @(
        (Join-Path $scriptDir "fake_phone_8848.py"),      # 绿色包
        (Join-Path $root "tools\fake_phone_8848.py"),     # 仓库布局
        (Join-Path $scriptDir "tools\fake_phone_8848.py")
    )) { if (Test-Path $p) { return (Resolve-Path $p).Path } }
    return $null
}

function Test-Snapshot([int]$p) {
    try {
        $r = Invoke-WebRequest -Uri "http://127.0.0.1:$p/snapshot" -UseBasicParsing -TimeoutSec 8
        if ($r.StatusCode -eq 200 -and $r.RawContentLength -gt 1000) {
            return @{ ok = $true; bytes = $r.RawContentLength }
        }
        return @{ ok = $false; why = "HTTP $($r.StatusCode)，长度 $($r.RawContentLength)" }
    } catch {
        return @{ ok = $false; why = $_.Exception.Message }
    }
}

$exePath = Find-Exe
if (-not $exePath) {
    Write-Host "找不到 CarModeLiteDesktop.exe，先编一个：" -ForegroundColor Red
    Write-Host "  make desktop DESK_CC=x86_64-w64-mingw32-gcc" -ForegroundColor Yellow
    exit 2
}
Write-Host "exe: $exePath"

$fakeProc = $null
$serial = $null

if ($Fake) {
    # ── 假手机模式：不需要 USB、不需要 adb ──
    # ⚠ 不能直接找 "python.exe"：Windows 自带一个同名占位程序（WindowsApps 里
    #   那个 Store 存根），它能被 Get-Command 找到但一跑就什么都不做 ——
    #   于是假手机根本没起来，程序报「连接成功但只收到 0 字节」，很容易误判。
    #   这里按「真能跑」来挑：先 py 启动器，再常见安装路径，最后才 PATH 里的。
    $pyCands = @()
    $pyLaunch = Get-Command py.exe -ErrorAction SilentlyContinue
    if ($pyLaunch) { $pyCands += ,@($pyLaunch.Source, @("-3")) }
    foreach ($p in @(
        "$env:LOCALAPPDATA\Programs\Python\Python39\python.exe",
        "$env:LOCALAPPDATA\Programs\Python\Python310\python.exe",
        "$env:LOCALAPPDATA\Programs\Python\Python311\python.exe",
        "$env:LOCALAPPDATA\Programs\Python\Python312\python.exe",
        "$env:LOCALAPPDATA\Programs\Python\Python313\python.exe",
        "C:\Python39\python.exe"
    )) { if (Test-Path $p) { $pyCands += ,@($p, @()) } }

    $pyExe = $null; $pyPre = @()
    foreach ($c in $pyCands) {
        try {
            $v = & $c[0] @($c[1] + @("-c", "print(1)")) 2>$null
            if (($v -join "") -match "1") { $pyExe = $c[0]; $pyPre = $c[1]; break }
        } catch { }
    }
    if (-not $pyExe) { Write-Host "找不到能用的 python（WindowsApps 里那个是占位程序，不算）" -ForegroundColor Red; exit 2 }

    $script = Find-FakePhone
    if (-not $script) { Write-Host "找不到 fake_phone_8848.py（绿色包里它应该和脚本同目录）" -ForegroundColor Red; exit 2 }
    Write-Host "启动假手机（$script），端口 $Port" -ForegroundColor Cyan
    $fakeErr = Join-Path $env:TEMP "carmode_fake_err.txt"
    $fakeArgs = @($pyPre) + @($script, "--port", "$Port")
    $fakeProc = Start-Process -FilePath $pyExe -ArgumentList $fakeArgs -PassThru -WindowStyle Hidden -RedirectStandardError $fakeErr
    Start-Sleep -Seconds 2
    if ($fakeProc.HasExited) {
        Write-Host "假手机启动失败（退出码 $($fakeProc.ExitCode)）：" -ForegroundColor Red
        Get-Content $fakeErr -Encoding UTF8 -ErrorAction SilentlyContinue | Select-Object -Last 6 |
            ForEach-Object { Write-Host "  $_" -ForegroundColor DarkGray }
        Write-Host "  最常见原因：本机 $Port 端口被占了 —— 先跑 'adb forward --remove-all'，" -ForegroundColor Yellow
        Write-Host "  或关掉别的假手机/浏览器页签，再试。" -ForegroundColor Yellow
        exit 2
    }
} else {
    $adb = Find-Adb
    if (-not $adb) {
        Write-Host "找不到 adb.exe。" -ForegroundColor Red
        Write-Host "  下载 platform-tools 解压后用 -Adb 指定，或设置环境变量 ADB："
        Write-Host "  https://dl.google.com/android/repository/platform-tools-latest-windows.zip"
        exit 2
    }
    Write-Host "adb: $adb"

    Write-Host ""
    Write-Host "手机上要做的两件事（顺序不能反）：" -ForegroundColor Cyan
    Write-Host "  1) 打开「智能车载 / Jovi InCar」→ 无线连接 → 停在『等待车机连接』"
    Write-Host "  2) 打开 CarMode App → 点「连接并投屏」，看到 http://手机IP:8848/"
    Write-Host "  （USB 调试要打开，插线后点过『允许』）"
    Write-Host ""

    try { & $adb start-server 2>&1 | Out-Null } catch { }

    $dev = $null
    for ($i = 0; $i -lt 15; $i++) {
        $lines = @(& $adb devices 2>&1)
        $dev = $lines | Where-Object { $_ -match "\sdevice$" } | Select-Object -First 1
        if ($dev) { break }
        if ($lines | Where-Object { $_ -match "unauthorized" }) {
            Write-Host "  手机已插上但还没授权 —— 请在手机上点『允许 USB 调试』" -ForegroundColor Yellow
        }
        Start-Sleep -Seconds 1
    }
    if (-not $dev) {
        Write-Host "没等到手机。先跑 adb devices 看看：" -ForegroundColor Red
        & $adb devices
        exit 3
    }
    $serial = ($dev -split "\s+")[0]
    Write-Host "手机已连接：$serial" -ForegroundColor Green

    # 老转发先清掉（没有它会报 "listener not found"，属正常，不要当失败）
    try { & $adb -s $serial forward --remove "tcp:$Port" 2>&1 | Out-Null } catch { }

    $fwd = ""
    try { $fwd = (& $adb -s $serial forward "tcp:$Port" "tcp:$Port" 2>&1) -join " " } catch { $fwd = $_.Exception.Message }
    if ($LASTEXITCODE -ne 0 -or $fwd -match "error") {
        Write-Host "adb forward 失败：$fwd" -ForegroundColor Red
        if ($fwd -match "cannot bind|只允许使用一次") {
            Write-Host "  本机 $Port 端口被别的程序占了。先关掉它（比如另一个假手机/浏览器页签），再试。" -ForegroundColor Yellow
        }
        exit 4
    }
    Write-Host "已转发 tcp:$Port → 手机 tcp:$Port" -ForegroundColor Green
}

# ── 起程序前先自己取一帧，把「连不上」和「程序有问题」分开 ──
Write-Host ""
Write-Host "自检：GET http://127.0.0.1:$Port/snapshot ..."
$snap = Test-Snapshot $Port
if ($snap.ok) {
    Write-Host "取到一帧 JPEG：$($snap.bytes) 字节" -ForegroundColor Green
} else {
    Write-Host "取帧失败：$($snap.why)" -ForegroundColor Yellow
    if (-not $Fake) {
        Write-Host "  这条通常是【手机侧还没开始投屏】，不是本机问题。请确认：" -ForegroundColor Yellow
        Write-Host "    · CarMode App 里点了「连接并投屏」，并且界面显示 http://...:8848/"
        Write-Host "    · Jovi InCar 处于『等待车机连接』（不是停在首页）"
    }
    Write-Host "  仍然继续启动程序 —— 它会自己每秒重试一次；按 Esc 退出。" -ForegroundColor DarkGray
}

# ── 起程序 ──
Write-Host ""
Write-Host "启动 $exePath" -ForegroundColor Cyan
Write-Host "（全屏；按 Esc 退出）" -ForegroundColor DarkGray
$env:CARMODE_PORT = "$Port"
$p = Start-Process -FilePath $exePath -WorkingDirectory (Split-Path -Parent $exePath) -PassThru
$p.WaitForExit()

if ($fakeProc) {
    try { Stop-Process -Id $fakeProc.Id -Force } catch { }
}
if ($serial) {
    try { & $adb -s $serial forward --remove "tcp:$Port" 2>&1 | Out-Null } catch { }
    Write-Host "已收掉转发。" -ForegroundColor DarkGray
}

$log = Join-Path (Split-Path -Parent $exePath) "carlife-log.txt"
if (-not (Test-Path $log)) { $log = "D:\carlife-log.txt" }
Write-Host ""
if (Test-Path $log) {
    Write-Host "程序日志：$log" -ForegroundColor DarkGray
    Get-Content $log -Encoding UTF8 -Tail 12
} else {
    Write-Host "没找到日志文件（车机上它会写在程序同目录或盘根）" -ForegroundColor DarkGray
}
exit 0
