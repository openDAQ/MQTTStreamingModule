# Starts the Mosquitto broker the tests run against, in the background, with two listeners:
#   1883 - anonymous clients allowed; a client sending a user name must match the password file
#   1884 - anonymous clients rejected; the password file only
# The password file holds the single test user the authentication tests log in with.
#
# Usage: start_test_broker.ps1 [-StopRunning]
#   -StopRunning  stop an already running Mosquitto (e.g. the service the installer registered) first, as it holds
#                 port 1883. Used by CI; on a development machine, stop it yourself or change the ports.
#
# Environment overrides: MQTT_TEST_BROKER_DIR (work folder), MQTT_TEST_PORT_ANONYMOUS, MQTT_TEST_PORT_AUTHENTICATED,
# MOSQUITTO_DIR (Mosquitto install folder).

param([switch]$StopRunning)

$ErrorActionPreference = 'Stop'

$TestUsername = 'daq_test_user'
$TestPassword = 'daq_test_password'

$PortAnonymous = if ($env:MQTT_TEST_PORT_ANONYMOUS) { $env:MQTT_TEST_PORT_ANONYMOUS } else { '1883' }
$PortAuthenticated = if ($env:MQTT_TEST_PORT_AUTHENTICATED) { $env:MQTT_TEST_PORT_AUTHENTICATED } else { '1884' }
$BrokerDir = if ($env:MQTT_TEST_BROKER_DIR) { $env:MQTT_TEST_BROKER_DIR } else { Join-Path $env:TEMP 'daq_mqtt_test_broker' }
$MosquittoDir = if ($env:MOSQUITTO_DIR) { $env:MOSQUITTO_DIR } else { Join-Path $env:ProgramFiles 'mosquitto' }

$Mosquitto = Join-Path $MosquittoDir 'mosquitto.exe'
$MosquittoPasswd = Join-Path $MosquittoDir 'mosquitto_passwd.exe'

if ($StopRunning) {
    Stop-Service mosquitto -ErrorAction SilentlyContinue
    Get-Process mosquitto -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 500
}

New-Item -ItemType Directory -Force -Path $BrokerDir | Out-Null
$PasswdFile = Join-Path $BrokerDir 'passwd'
$ConfFile = Join-Path $BrokerDir 'mosquitto.conf'
$LogFile = Join-Path $BrokerDir 'mosquitto.log'
Remove-Item -Force -ErrorAction SilentlyContinue $PasswdFile, $LogFile

# "-c" together with "-b" is not supported by older Mosquitto versions - create the file first
New-Item -ItemType File -Force -Path $PasswdFile | Out-Null
& $MosquittoPasswd -b $PasswdFile $TestUsername $TestPassword
if ($LASTEXITCODE -ne 0) { throw "mosquitto_passwd failed with exit code $LASTEXITCODE" }

# Mosquitto takes forward slashes in the paths of its config
$PasswdPath = $PasswdFile -replace '\\', '/'
$LogPath = $LogFile -replace '\\', '/'
@"
per_listener_settings true
log_dest file $LogPath

listener $PortAnonymous
allow_anonymous true
password_file $PasswdPath

listener $PortAuthenticated
allow_anonymous false
password_file $PasswdPath
"@ | Set-Content -Encoding ascii $ConfFile

Start-Process -FilePath $Mosquitto -ArgumentList '-c', "`"$ConfFile`"" -WindowStyle Hidden

foreach ($port in @($PortAnonymous, $PortAuthenticated)) {
    $listening = $false
    for ($i = 0; $i -lt 50 -and -not $listening; $i++) {
        try {
            $client = New-Object System.Net.Sockets.TcpClient('127.0.0.1', [int]$port)
            $client.Close()
            $listening = $true
        } catch {
            Start-Sleep -Milliseconds 100
        }
    }
    if (-not $listening) {
        if (Test-Path $LogFile) { Get-Content $LogFile | Write-Host }
        throw "The test broker does not listen on port $port"
    }
}

Write-Host "Test broker is running: anonymous allowed on $PortAnonymous, authenticated only on $PortAuthenticated (config: $ConfFile)"
