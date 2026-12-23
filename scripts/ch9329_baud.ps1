<#
.SYNOPSIS
  Inspect or change the serial baud rate of a WCH CH9329 USB-to-HID module.
.DESCRIPTION
  Reads current CH9329 configuration via CMD_GET_PARA_CFG (0x08).
  When -Action set is specified, updates the baud rate via CMD_SET_PARA_CFG (0x09),
  resets the chip via CMD_RESET (0x0F), and verifies communication at the new baud rate.

  WARNING: Changing the CH9329 EEPROM baud rate affects all local tools using this
  hardware module (e.g., WeCom.Tool defaults to 9600 unless updated). CrossDesk
  auto-detects both 115200 and 9600.
.EXAMPLE
  .\scripts\ch9329_baud.ps1 -Action info
.EXAMPLE
  .\scripts\ch9329_baud.ps1 -Action set -TargetBaud 115200
.EXAMPLE
  .\scripts\ch9329_baud.ps1 -Action set -TargetBaud 9600
#>
[CmdletBinding()]
param(
  [ValidateSet('info', 'set')]
  [string]$Action = 'info',

  [string]$PortName = '',

  [ValidateSet(9600, 19200, 38400, 57600, 115200)]
  [int]$TargetBaud = 115200
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Get-Checksum([byte[]]$Bytes, [int]$Count) {
  $sum = 0
  for ($i = 0; $i -lt $Count; $i++) {
    $sum += $Bytes[$i]
  }
  return [byte]($sum -band 0xFF)
}

function Send-Ch9329Frame([System.IO.Ports.SerialPort]$Port, [byte[]]$Frame, [int]$ExpectedMinBytes, [int]$WaitMs) {
  $Port.DiscardInBuffer()
  $Port.Write($Frame, 0, $Frame.Length)
  Start-Sleep -Milliseconds $WaitMs
  $buf = New-Object byte[] 128
  $total = 0
  for ($attempt = 0; $attempt -lt 4 -and $total -lt $ExpectedMinBytes; $attempt++) {
    try {
      $n = $Port.Read($buf, $total, $buf.Length - $total)
      if ($n -le 0) { break }
      $total += $n
    } catch [System.TimeoutException] {
      break
    }
  }
  $result = New-Object byte[] $total
  if ($total -gt 0) {
    [Array]::Copy($buf, 0, $result, 0, $total)
  }
  return $result
}

function Probe-Ch9329([string]$CandidatePort, [int]$Baud) {
  $port = New-Object System.IO.Ports.SerialPort $CandidatePort, $Baud, 'None', 8, 'One'
  $port.ReadTimeout = 200
  $port.WriteTimeout = 400
  $port.DtrEnable = $false
  $port.RtsEnable = $false
  try {
    $port.Open()
    [byte[]]$cmdInfo = 0x57, 0xAB, 0x00, 0x01, 0x00, 0x03
    $reply = Send-Ch9329Frame $port $cmdInfo 14 ($Baud -ge 57600 ? 30 : 80)
    if ($reply.Length -ge 14 -and $reply[0] -eq 0x57 -and $reply[1] -eq 0xAB -and
        $reply[3] -eq 0x81 -and $reply[13] -eq (Get-Checksum $reply 13)) {
      return @{
        Port = $CandidatePort
        Baud = $Baud
        VersionByte = $reply[5]
        UsbConnected = ($reply[6] -eq 0x01)
      }
    }
  } catch {
    # Ignore unavailable/non-CH9329 ports
  } finally {
    if ($port.IsOpen) { $port.Close() }
    $port.Dispose()
  }
  return $null
}

$ports = if ($PortName) { @($PortName) } else {
  [System.IO.Ports.SerialPort]::GetPortNames() | Sort-Object -Descending
}
$bauds = @(115200, 9600, 57600, 38400, 19200)

$detected = $null
foreach ($p in $ports) {
  foreach ($b in $bauds) {
    $hit = Probe-Ch9329 $p $b
    if ($hit) {
      $detected = $hit
      break
    }
  }
  if ($detected) { break }
}

if (-not $detected) {
  throw "No CH9329 device detected on ports: $($ports -join ', ')"
}

$fwMajor = ($detected.VersionByte -shr 4) - 2
$fwMinor = $detected.VersionByte -band 0x0F
Write-Host ("Detected CH9329 on {0} @ {1} bps (FW raw=0x{2:X2}, USB connected={3})" -f `
  $detected.Port, $detected.Baud, $detected.VersionByte, $detected.UsbConnected)

$port = New-Object System.IO.Ports.SerialPort $detected.Port, $detected.Baud, 'None', 8, 'One'
$port.ReadTimeout = 300
$port.WriteTimeout = 500
$port.DtrEnable = $false
$port.RtsEnable = $false
try {
  $port.Open()
  # CMD_GET_PARA_CFG: 57 AB 00 08 00 0A
  [byte[]]$cmdGetCfg = 0x57, 0xAB, 0x00, 0x08, 0x00, 0x0A
  $cfgReply = Send-Ch9329Frame $port $cmdGetCfg 56 120
  if ($cfgReply.Length -lt 56 -or $cfgReply[0] -ne 0x57 -or $cfgReply[1] -ne 0xAB -or
      $cfgReply[3] -ne 0x88 -or $cfgReply[4] -ne 0x32 -or
      $cfgReply[55] -ne (Get-Checksum $cfgReply 55)) {
    throw "Invalid CMD_GET_PARA_CFG response ($($cfgReply.Length) bytes)."
  }

  $currentBaud = ([int]$cfgReply[8] -shl 24) -bor ([int]$cfgReply[9] -shl 16) -bor
                 ([int]$cfgReply[10] -shl 8) -bor [int]$cfgReply[11]
  Write-Host ("EEPROM config: workMode=0x{0:X2}, serialMode=0x{1:X2}, addr=0x{2:X2}, baud={3}" -f `
    $cfgReply[5], $cfgReply[6], $cfgReply[7], $currentBaud)

  if ($Action -eq 'info') {
    return
  }

  if ($currentBaud -eq $TargetBaud) {
    Write-Host "CH9329 is already configured at $TargetBaud bps. No EEPROM write needed."
    return
  }

  # Build CMD_SET_PARA_CFG (0x09) with 50-byte payload copied from GET_PARA_CFG.
  $setFrame = New-Object byte[] 56
  $setFrame[0] = 0x57
  $setFrame[1] = 0xAB
  $setFrame[2] = 0x00
  $setFrame[3] = 0x09
  $setFrame[4] = 0x32
  [Array]::Copy($cfgReply, 5, $setFrame, 5, 50)
  $setFrame[8]  = [byte](($TargetBaud -shr 24) -band 0xFF)
  $setFrame[9]  = [byte](($TargetBaud -shr 16) -band 0xFF)
  $setFrame[10] = [byte](($TargetBaud -shr 8) -band 0xFF)
  $setFrame[11] = [byte]($TargetBaud -band 0xFF)
  $setFrame[55] = Get-Checksum $setFrame 55

  $setReply = Send-Ch9329Frame $port $setFrame 7 150
  if ($setReply.Length -lt 7 -or $setReply[3] -ne 0x89 -or $setReply[5] -ne 0x00) {
    throw "CMD_SET_PARA_CFG failed: $([BitConverter]::ToString($setReply))"
  }

  # CMD_RESET (0x0F): 57 AB 00 0F 00 11
  [byte[]]$cmdReset = 0x57, 0xAB, 0x00, 0x0F, 0x00, 0x11
  $port.Write($cmdReset, 0, $cmdReset.Length)
  Write-Host "EEPROM updated to $TargetBaud bps; resetting CH9329..."
} finally {
  if ($port.IsOpen) { $port.Close() }
  $port.Dispose()
}

Start-Sleep -Milliseconds 700
$verified = Probe-Ch9329 $detected.Port $TargetBaud
if (-not $verified) {
  throw "CH9329 did not respond at $TargetBaud bps after reset. Try replugging USB."
}
Write-Host "Verified CH9329 responding on $($verified.Port) @ $($verified.Baud) bps!"
