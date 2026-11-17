# pktmon_onpc.ps1 — 在 grandMA2 onPC 所在机器(2.0.0.166)上全量抓包
# 用法: 管理员 PowerShell 运行本脚本, 期间在 onPC 上操作(删加 NPU 条目/推场景),
#       脚本自动 60 秒后停止并输出 C:\onpc_capture.txt, 拷回分析机即可。
# 需 Windows 10 1803+ 内置 pktmon, 无需安装任何工具。

$ErrorActionPreference = "Stop"
$etl = "C:\onpc_capture.etl"
$txt = "C:\onpc_capture.txt"
$seconds = if ($args.Count -ge 1) { [int]$args[0] } else { 60 }

Write-Host "启动 PktMon 全量抓包 $seconds 秒 (期间请操作 onPC: NPU 删加条目/推场景)..." -ForegroundColor Green
pktmon filter remove 2>$null | Out-Null
pktmon start --capture --pkt-size 0 -f $etl | Out-Null

$end = (Get-Date).AddSeconds($seconds)
while ((Get-Date) -lt $end) {
    Write-Host ("剩余 {0}s" -f [int]($end - (Get-Date)).TotalSeconds) -ForegroundColor Yellow
    Start-Sleep -Seconds 5
}

Write-Host "停止抓包并转换..." -ForegroundColor Green
pktmon stop | Out-Null
pktmon format $etl -o $txt | Out-Null

# 预过滤: 只保留 UDP 行及其上下文, 缩小文件便于回拷
$udp = Select-String -Path $txt -Pattern ": UDP" | ForEach-Object { $_.Line.Trim() }
$groups = $udp | ForEach-Object {
    if ($_ -match '(\d+\.\d+\.\d+\.\d+)\.(\d+) > ([\d\.]+)\.(\d+): UDP, length (\d+)') {
        [pscustomobject]@{ Src = $matches[1]; Sport = [int]$matches[2]; Dst = $matches[3]; Dport = [int]$matches[4]; Len = [int]$matches[5] }
    }
}
$summary = $groups | Group-Object { "$($_.Src).$($_.Sport) -> $($_.Dst).$($_.Dport)" } |
    Sort-Object Count -Descending | Select-Object -First 40
$out = "C:\onpc_udp_summary.txt"
$summary | ForEach-Object { "{0,8}  {1}" -f $_.Count, $_.Name } | Set-Content $out -Encoding UTF8

Write-Host "完成:" -ForegroundColor Green
Write-Host "  原始文本: $txt (可拷回工作区分析包内容)"
Write-Host "  UDP 汇总: $out" -ForegroundColor Cyan
Get-Content $out
