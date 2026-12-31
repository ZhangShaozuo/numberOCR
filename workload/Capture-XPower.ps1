#requires -Version 5.1
<#
示例： .\Capture-XPower.ps1
多设备： .\Capture-XPower.ps1 -Target '设备连接标识'
自定义目录： .\Capture-XPower.ps1 -OutputRoot 'D:\Power Logs'
联动模式：由 run_test.bat 通过标准输入发送 START、STOP、EXPORT，仅在停止后取回一次 dubai.db。
只记录手机时间和导出文件，不清空数据库，不计算应用功耗。
#>
[CmdletBinding()]
param(
    [string]$Target,
    [string]$OutputRoot = $PSScriptRoot,
    [string]$HdcPath = 'hdc',
    [switch]$Controlled
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
if ($Controlled) {
    [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
}
function Wait-Control([string]$Expected) {
    $line = [Console]::ReadLine()
    if ($line -cne $Expected) { throw "联动控制中断，期望指令 $Expected" }
}
function Send-Control([string]$Value) {
    [Console]::Out.WriteLine("XPOWER_$Value")
    [Console]::Out.Flush()
}

$remote = '/data/service/el2/100/xpower'
$hdc = (Get-Command -Name $HdcPath -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
$prefix = @()
$runLog = $null
$issues = New-Object 'System.Collections.Generic.List[string]'

function Write-CaptureWarning([string]$Message) {
    $issues.Add($Message)
    Write-Warning $Message
    Add-Content -LiteralPath $timeline -Encoding UTF8 -Value "[警告] $Message"
    Add-Content -LiteralPath $runLog -Encoding UTF8 -Value "[警告] $Message"
}

function Invoke-CaptureHdc([string[]]$Arguments) {
    $argv = @($prefix) + $Arguments
    $saved = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        $lines = & $hdc @argv 2>&1
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $saved
    }
    if ($null -eq $lines) { $lines = @() }
    $result = ($lines -join "`n").Trim()
    if ($runLog) {
        $entry = "[电脑 $(Get-Date -Format 'HH:mm:ss.fff')] hdc $($argv -join ' ')   exit=$code`r`n$result"
        Add-Content -LiteralPath $runLog -Encoding UTF8 -Value $entry
    }
    if ($code -ne 0 -or $result -match '(?im)\[fail(?:ed)?\]|\[error\]|^\s*(error\b|failed\b|fail:|unknown option|invalid (option|argument)|usage:)|permission denied|no such file or directory|device not found|no connected devices') {
        throw "hdc $($Arguments -join ' ') (exit=$code) $result"
    }
    return $result
}

function Get-PhoneClock {
    $raw = Invoke-CaptureHdc -Arguments @('shell', "date +$clockFormat")
    if ($raw -notmatch '(?m)^([0-9]{10,})_([0-9]{4}-[0-9]{2}-[0-9]{2})_([0-9]{2}:[0-9]{2}:[0-9]{2})_([^_\s]*)(?:_([^\s]*))?\s*$') {
        throw "无法解析手机时间：$raw"
    }
    $ms = [long]$Matches[1] * 1000
    $display = "$($Matches[2]) $($Matches[3])"
    $zone = $Matches[4]
    $fraction = $Matches[5]
    $precision = '秒'
    if ($fraction -match '^[0-9]{3,9}$') {
        $digits = $fraction.Substring(0,3)
        $display += ".$digits"
        $ms += [int]$digits
        $precision = '毫秒'
    }
    if ($zone -match '^[+-][0-9]{2}:?[0-9]{2}$') { $display += " $zone" }
    return [pscustomobject]@{Display=$display; UnixMs=$ms; Precision=$precision}
}

function Save-PhoneMark([string]$Label, $Clock) {
    $line = "$Label  $($Clock.Display)    Unix毫秒=$($Clock.UnixMs)    记录单位=$($Clock.Precision)"
    Add-Content -LiteralPath $timeline -Encoding UTF8 -Value $line
    Write-Host $line -ForegroundColor Cyan
}

function Receive-PowerFile([string]$Source, [string]$Destination) {
    $null = Invoke-CaptureHdc -Arguments @('file','recv',$Source,$Destination)
    if (!(Test-Path -LiteralPath $Destination -PathType Leaf) -or (Get-Item -LiteralPath $Destination).Length -eq 0) {
        throw "未收到有效文件：$Destination"
    }
}

function Save-PowerDatabase([string]$Directory) {
    # 保留原 BAT 的调用顺序。各版本服务支持的参数以设备实际输出为准。
    foreach ($option in @('-b','-f')) {
        try {
            $null = Invoke-CaptureHdc -Arguments @('shell',"hidumper -s 1213 -a '$option'")
        } catch {
            Write-CaptureWarning "1213 $option 调用异常，继续尝试复制数据库。$_"
        }
    }
    Receive-PowerFile "$remote/dubai.db" (Join-Path $Directory 'dubai.db')
    if ($Controlled) { return }
    # 同目录保存可能尚未并入主库的 SQLite 日志。在线复制不保证事务一致性。
    try {
        $names = Invoke-CaptureHdc -Arguments @('shell',"ls -1 $remote")
        foreach ($name in @('dubai.db-wal','dubai.db-journal')) {
            if (($names -split '\r?\n') -contains $name) {
                try {
                    Receive-PowerFile "$remote/$name" (Join-Path $Directory $name)
                } catch { Write-CaptureWarning "附属文件 $name 导出异常。$_" }
            }
        }
    } catch { Write-CaptureWarning "无法检查数据库附属文件。$_" }
}

function Receive-PowerFolder([string]$Source, [string]$Destination) {
    try {
        Write-Host "正在导出 $Source ..."
        $null = [IO.Directory]::CreateDirectory($Destination)
        $null = Invoke-CaptureHdc -Arguments @('file','recv',$Source,$Destination)
        $sample = Get-ChildItem -LiteralPath $Destination -Recurse -File -Force | Select-Object -First 1
        if (!$sample) { throw '本地未收到文件，源目录可能为空或无读取权限。' }
    } catch { Write-CaptureWarning "$Source 导出不完整。$_" }
}

$listing = Invoke-CaptureHdc -Arguments @('list','targets')
$devices = @($listing -split '\r?\n' | ForEach-Object { $_.Trim() } |
    Where-Object { $_ -and $_ -notmatch '^\[' })
if (!$devices.Count) { throw '未找到手机。请检查连接和调试授权，再运行 hdc list targets。' }
if (!$Target) {
    if ($devices.Count -ne 1) { throw "检测到多台设备，请用 -Target 指定其中一台：$($devices -join ', ')" }
    $Target = $devices[0]
}
if ($devices -cnotcontains $Target) { throw "设备 $Target 未连接。当前设备：$($devices -join ', ')" }
$prefix = @('-t',$Target)
# 启动时探测日期格式，避免将探测开销计入按键时间。
$clockFormat = '%s_%Y-%m-%d_%H:%M:%S_%z_%N'
try { $probe = Get-PhoneClock } catch {
    $clockFormat = '%s_%Y-%m-%d_%H:%M:%S_%z'
    $probe = Get-PhoneClock
}

$root = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputRoot)
$folder = Join-Path $root ("PowerTest_" + (Get-Date -Format 'yyyyMMdd_HHmmss_fff'))
$after = Join-Path $folder 'end'
if (Test-Path -LiteralPath $folder) { throw "目录已存在：$folder" }
$null = [IO.Directory]::CreateDirectory($after)
$runLog = Join-Path $folder 'hdc.log'
$timeline = Join-Path $folder 'time.txt'
Set-Content -LiteralPath $timeline -Value "设备 $Target`r`n以下为手机时间，取自按键后设备执行 date 的时刻。" -Encoding UTF8
Write-Host "设备 $Target    手机时间 $($probe.Display)"
Write-Host "保存位置 $folder"
if ($Controlled) {
    Send-Control 'READY'
    Wait-Control 'START'
    $start = Get-PhoneClock
    Save-PhoneMark '推理启动请求' $start
    Send-Control 'STARTED'
    Wait-Control 'STOP'
} else {
    $before = Join-Path $folder 'start'
    $null = [IO.Directory]::CreateDirectory($before)
    Write-Host '请保持 HDC 连接。首份数据库导出完毕后，再执行被测操作。'
    $null = Read-Host '按回车开始测试'
    $start = Get-PhoneClock
    Save-PhoneMark '第一次回车（开始）' $start
    Write-Host '正在导出测试前数据库 ...'
    try {
        Save-PowerDatabase $before
    } catch {
        Write-CaptureWarning "首份数据库导出失败，请先检查设备权限和路径。$_"
        throw "未取得测试前数据库，已停止。详情见 $runLog"
    }
    $ready = Get-PhoneClock
    Save-PhoneMark '首份数据库导出完成' $ready
    Write-Host '现在可以执行被测操作。' -ForegroundColor Green
    $null = Read-Host '操作完成后，再按回车结束测试'
}
$finish = $null
while (!$finish) {
    try { $finish = Get-PhoneClock } catch {
        Write-CaptureWarning "未取得手机结束时间。$_"
        if ($Controlled) { break }
        $null = Read-Host "请恢复设备 $Target 的连接，按回车重试，或按 Ctrl+C 退出"
    }
}
if ($finish) {
    if ($Controlled) {
        Save-PhoneMark '推理停止请求' $finish
        $summary = @("推理请求区间 $(( $finish.UnixMs - $start.UnixMs ) / 1000.0) 秒")
        $backwards = $finish.UnixMs -lt $start.UnixMs
    } else {
        Save-PhoneMark '测试结束（导出前）' $finish
        $summary = @("起止间隔（含首份数据库导出） $(($finish.UnixMs - $start.UnixMs) / 1000.0) 秒",
                     "首份导出完成至结束 $(($finish.UnixMs - $ready.UnixMs) / 1000.0) 秒")
        $backwards = $finish.UnixMs -lt $ready.UnixMs -or $ready.UnixMs -lt $start.UnixMs
    }
    if ($backwards) { Write-CaptureWarning '手机时间发生倒退，请核对本次测试的时间区间。' }
    Add-Content -LiteralPath $timeline -Encoding UTF8 -Value $summary
    $summary | ForEach-Object { Write-Host $_ }
}
if ($Controlled) {
    Wait-Control 'EXPORT'
    try {
        $exportTime = Get-PhoneClock
        Save-PhoneMark '结束快照导出前' $exportTime
    } catch { Write-CaptureWarning "导出前手机时间不可用。$_" }
}
Write-Host '正在导出测试后数据库 ...'
try { Save-PowerDatabase $after } catch {
    Write-CaptureWarning "结束数据库导出失败。$_"
}
if (!$Controlled) {
    Receive-PowerFolder "$remote/backup" (Join-Path $after 'archives')
    Receive-PowerFolder '/data/log/hilog' (Join-Path $after 'logs')
}
Write-Host "结果目录 $folder"
if ($issues.Count) {
    Write-Warning "有 $($issues.Count) 项异常，请查看 time.txt 和 hdc.log。"
    exit 1
}
if ($Controlled) {
    Write-Host "已保存 $(Join-Path $after 'dubai.db')"
    Send-Control 'EXPORTED'
} else {
    Write-Host '两份数据库、备份和 HiLog 已导出。' -ForegroundColor Green
}
