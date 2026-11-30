<#
.SYNOPSIS
    Sends files, directories, or diagnostic text to Flipper Zero via USB CDC Serial.
.DESCRIPTION
    Auto-detects Flipper Zero Virtual COM Port (VID_0483&PID_5740) and streams data
    directly to /ext/bubbsy_exfil/ on the microSD card using the [Bubbsy] Serial Bridge protocol.
    Bypasses USB Mass Storage restrictions and requires no SD card unmounting.
.PARAMETER FilePath
    Path to the local file to upload.
.PARAMETER RawText
    Raw string to pipe to Flipper in stream log mode.
.PARAMETER Ping
    Sends a ping beacon to test connection and handshake.
.EXAMPLE
    .\Send-FlipperFile.ps1 -FilePath ".\report.pdf"
    .\Send-FlipperFile.ps1 -RawText (Get-ComputerInfo | Out-String)
    .\Send-FlipperFile.ps1 -Ping
#>
[CmdletBinding(DefaultParameterSetName = "File")]
param (
    [Parameter(ParameterSetName = "File", Mandatory = $true, Position = 0)]
    [string]$FilePath,

    [Parameter(ParameterSetName = "Text", Mandatory = $true)]
    [string]$RawText,

    [Parameter(ParameterSetName = "Ping", Mandatory = $true)]
    [switch]$Ping,

    [Parameter()]
    [string]$ComPort,

    [Parameter()]
    [int]$BaudRate = 115200
)

function Get-FlipperComPort {
    Write-Host "[*] Searching for Flipper Zero COM port..." -ForegroundColor Cyan
    $p = Get-CimInstance Win32_SerialPort | Where-Object { $_.PNPDeviceID -match "VID_0483&PID_5740" }
    if ($p) {
        Write-Host "[+] Found Flipper Zero on $($p.DeviceID) ($($p.Description))" -ForegroundColor Green
        return $p.DeviceID
    }
    # Fallback to PNP entity
    $dev = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match "VID_0483&PID_5740" -and $_.Class -eq "Ports" }
    if ($dev -and $dev.FriendlyName -match "\((COM\d+)\)") {
        $port = $Matches[1]
        Write-Host "[+] Found Flipper Zero on $port ($($dev.FriendlyName))" -ForegroundColor Green
        return $port
    }
    return $null
}

# Pre-flight parameter validation
if ($PSCmdlet.ParameterSetName -eq "File") {
    if (-not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
        if (Test-Path -LiteralPath $FilePath -PathType Container) {
            Write-Error "[-] '$FilePath' is a directory. Please specify an individual file path (e.g. -FilePath '.\README.md')."
        } else {
            Write-Error "[-] File not found: $FilePath"
        }
        exit 1
    }
}

if (-not $ComPort) {
    $ComPort = Get-FlipperComPort
    if (-not $ComPort) {
        Write-Error "[-] Could not automatically locate Flipper Zero COM port. Please specify -ComPort COMx."
        exit 1
    }
}

Write-Host "[*] Opening $ComPort at $BaudRate baud..." -ForegroundColor Cyan
$port = New-Object System.IO.Ports.SerialPort($ComPort, $BaudRate, "None", 8, "One")
$port.ReadTimeout = 3000
$port.WriteTimeout = 3000

try {
    $port.Open()

    if ($Ping) {
        Write-Host "[*] Sending Ping Beacon to Flipper..." -ForegroundColor Cyan
        $port.WriteLine(">>>BUBBSY_PING<<<")
        Start-Sleep -Milliseconds 100
        $resp = $port.ReadLine()
        Write-Host "[+] Flipper Response: $resp" -ForegroundColor Green
    }
    elseif ($PSCmdlet.ParameterSetName -eq "Text") {
        Write-Host "[*] Streaming raw text to Flipper log..." -ForegroundColor Cyan
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($RawText + "`r`n")
        $port.Write($bytes, 0, $bytes.Length)
        Write-Host "[+] Stream transmitted successfully!" -ForegroundColor Green
    }
    elseif ($PSCmdlet.ParameterSetName -eq "File") {
        $item = Get-Item -LiteralPath $FilePath
        $fileName = $item.Name
        $fileBytes = [System.IO.File]::ReadAllBytes($item.FullName)
        $fileSize = $fileBytes.Length

        Write-Host "[*] Sending '$fileName' ($fileSize bytes) to /ext/bubbsy_exfil/$fileName..." -ForegroundColor Cyan

        $hdr = [System.Text.Encoding]::UTF8.GetBytes(">>>BUBBSY_FILE:${fileName}:${fileSize}<<<`n")
        $ftr = [System.Text.Encoding]::UTF8.GetBytes("`n>>>BUBBSY_EOF<<<`n")

        $port.Write($hdr, 0, $hdr.Length)
        Start-Sleep -Milliseconds 50

        # Chunked write
        $chunkSize = 256
        $sent = 0
        while ($sent -lt $fileSize) {
            $count = [Math]::Min($chunkSize, $fileSize - $sent)
            $port.Write($fileBytes, $sent, $count)
            $sent += $count
            $pct = [Math]::Round(($sent / $fileSize) * 100, 1)
            Write-Progress -Activity "Uploading to Flipper Zero" -Status "$sent / $fileSize bytes ($pct%)" -PercentComplete $pct
            Start-Sleep -Milliseconds 2
        }

        $port.Write($ftr, 0, $ftr.Length)
        Write-Host "`n[*] Payload sent. Waiting for Flipper ACK..." -ForegroundColor Cyan

        try {
            $ack = $port.ReadLine()
            Write-Host "[+] Flipper ACK: $ack" -ForegroundColor Green
        } catch {
            Write-Warning "[!] No ACK received within timeout, but stream was sent."
        }
    }
}
finally {
    if ($port.IsOpen) {
        $port.Close()
    }
    Write-Host "[*] Closed $ComPort." -ForegroundColor DarkGray
}
