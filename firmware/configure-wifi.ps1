param(
    [string] $Port = 'COM3',
    [string] $Server,
    [switch] $ExistingBoard,
    [switch] $ConfigureManagement
)

$ErrorActionPreference = 'Stop'
$settings = @{}
if (-not $ConfigureManagement -or $ExistingBoard) {
    $ssid = Read-Host 'Wi-Fi SSID (leave blank to configure only the management password)'
    if ($ssid) {
        if ([Text.Encoding]::UTF8.GetByteCount($ssid) -notin (1..32)) {
            throw 'SSID must be 1 to 32 bytes'
        }
        $settings.ssid = $ssid
        $password = Read-Host 'Wi-Fi password' -AsSecureString
    }
}
if ($ConfigureManagement) {
    $managementPassword = Read-Host 'Wired management password (8 to 63 printable ASCII characters)' -AsSecureString
}
if (-not $ExistingBoard -and -not $settings.ContainsKey('ssid') -and -not $ConfigureManagement) {
    throw 'SSID is required for initial setup'
}
if (-not $ExistingBoard -and $settings.ContainsKey('ssid')) {
    if (-not $Server) { throw 'Pass the SSH host with -Server for initial setup' }
    $mqttPassword = ssh -o BatchMode=yes -o StrictHostKeyChecking=yes $Server 'cat /opt/wt32-wol/secrets/board-password'
    if ($LASTEXITCODE -ne 0 -or [string]$mqttPassword -notmatch '^[0-9a-f]{48}$') {
        throw 'Could not retrieve the device password over SSH'
    }
    $settings.mqtt_password = [string]$mqttPassword
}

$serial = [IO.Ports.SerialPort]::new($Port, 115200, 'None', 8, 'One')
$serial.Encoding = [Text.Encoding]::UTF8
$serial.ReadTimeout = 1000
$serial.DtrEnable = $true
$serial.RtsEnable = $true
function Copy-Secret([SecureString] $Secret, [string] $Field) {
    $pointer = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($Secret)
    try {
        $settings[$Field] = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($pointer)
    } finally {
        [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($pointer)
    }
}
try {
    if ($settings.ContainsKey('ssid')) { Copy-Secret $password 'wifi_password' }
    if ($ConfigureManagement) {
        Copy-Secret $managementPassword 'management_password'
        if ($settings.management_password -cnotmatch '^[ -~]{8,63}$') {
            throw 'Management password must be 8 to 63 printable ASCII characters'
        }
    }
    if ($settings.Count -eq 0) { throw 'No changes requested' }
    $serial.Open()
    $serial.DiscardInBuffer()
    $serial.WriteLine(($settings | ConvertTo-Json -Compress))
    $deadline = [DateTime]::UtcNow.AddSeconds(8)
    while ([DateTime]::UtcNow -lt $deadline) {
        try {
            switch ($serial.ReadLine().Trim()) {
                'Settings saved' { Write-Output 'Settings saved. The card is restarting.'; return }
                'Invalid settings' { throw 'The card rejected the settings' }
                'Could not save settings' { throw 'The card could not save the settings' }
            }
        } catch [TimeoutException] {}
    }
    throw 'The card did not acknowledge the settings'
} finally {
    $settings.Clear()
    $serial.Dispose()
}
