# 即時調整狀態燈的亮度，並預覽每種燈號。只到隨身棒下次重新啟動為止；要固定下來，改 led_pattern.h 的 LED_LEVELS_DEFAULT。
#   tools\led_try.ps1
$dev = @(Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue | Where-Object InstanceId -like 'USB\VID_303A&PID_4001*')
if ($dev.Count -ne 1) { "找到 $($dev.Count) 支隨身棒，要剛好一支。"; exit 1 }
$com = [regex]::Match($dev[0].FriendlyName, 'COM\d+').Value
$port = New-Object IO.Ports.SerialPort $com, 115200
$port.DtrEnable = $true; $port.WriteTimeout = 2000
try { $port.Open() } catch { "打不開 $com，可能有別的程式在用。"; exit 1 }
function Send([string]$s) { $port.Write("$s`r`n") }
$steady = 100; $blink = 100
@'

  輸入數字 0 到 100   連上時的亮度（預設 100）
  b 30               閃爍時的亮度（預設 100），會快閃 4 秒給你看
  t                  每種燈號各播放 5 秒
  直接按 Enter        結束

'@
try {
    while ($true) {
        $in = (Read-Host '亮度').Trim()
        if ($in -eq '') { break }
        elseif ($in -match '^\d+$' -and [int]$in -le 100) { $steady = [int]$in; Send "led $steady $blink"; Send 'led connected 1' }
        elseif ($in -match '^b\s*(\d+)$' -and [int]$Matches[1] -le 100) { $blink = [int]$Matches[1]; Send "led $steady $blink"; Send 'led connecting 4' }
        elseif ($in -eq 't') {
            foreach ($s in @('no-internet', '慢閃：電腦沒有分享網路'), @('connecting', '快閃：剛插上，或正在連線'),
                @('attention', '連閃兩下：需要處理'), @('off', '不亮：電腦在睡眠'), @('connected', '亮著不閃：已連上')) {
                "  $($s[1])"; Send "led $($s[0]) 5"; Start-Sleep -Seconds 5
            }
        }
        else { '  看不懂。輸入 0 到 100 的數字、b 加數字、t，或直接按 Enter。' }
    }
} finally { $port.Close() }
"選好了：連上時 $steady%，閃爍時 $blink%"
