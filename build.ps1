# Thin clients only. Build and serve the React app from the OLY server.
[CmdletBinding()]
param(
    [ValidateSet('windows', 'linux', 'android')] [string]$Target = 'windows',
    [ValidateSet('amd64', 'arm64')] [string]$Arch = 'amd64',
    [string]$Server = $env:OLY_SERVER,
    [switch]$Release,
    [switch]$SkipDeb
)

$ErrorActionPreference = 'Stop'
$bin = Join-Path $PSScriptRoot 'bin'
New-Item -ItemType Directory -Path $bin -Force | Out-Null
if ($Server -and $Server -cnotmatch '\A(?:https://[a-zA-Z0-9.\[\]:-]+|http://(?:localhost|127\.0\.0\.1|\[::1\])(?::[0-9]+)?)/?\z') {
    throw 'Set -Server to an HTTPS origin or a loopback HTTP origin with no path or credentials.'
}
if ($Release -and $Server -cnotmatch '^https://') { throw 'Release builds require -Server https://...' }

if ($Target -eq 'android') {
    $variant = if ($Release) { 'Release' } else { 'Debug' }
    $flavor = $variant.ToLowerInvariant()
    $gradleArgs = @('--no-daemon', "assemble$variant", "test$($variant)UnitTest")
    if ($Server) { $gradleArgs += "-PolyServer=$Server" }
    $localTools = Join-Path $PSScriptRoot '.tools\mobile'
    $oldSDK, $oldAndroidHome, $oldGradleHome = $env:ANDROID_HOME, $env:ANDROID_USER_HOME, $env:GRADLE_USER_HOME
    Push-Location (Join-Path $PSScriptRoot 'platform\android')
    try {
        if (-not $env:ANDROID_HOME -and -not $env:ANDROID_SDK_ROOT -and
            -not (Test-Path 'local.properties') -and
            (Test-Path (Join-Path $localTools 'sdk\build-tools\35.0.0\aapt2.exe'))) {
            $env:ANDROID_HOME = Join-Path $localTools 'sdk'
            if (-not $oldAndroidHome) { $env:ANDROID_USER_HOME = Join-Path $localTools 'androidhome' }
            if (-not $oldGradleHome) { $env:GRADLE_USER_HOME = Join-Path $localTools 'gradle' }
        }
        & .\gradlew.bat @gradleArgs
        if ($LASTEXITCODE -ne 0) { throw 'Android build failed' }
        $artifacts = @(Get-ChildItem -Path "build\outputs\apk\$flavor" -Filter '*.apk' -File)
        if ($artifacts.Count -ne 1) { throw 'Expected exactly one APK. Clean stale outputs in platform/android/build.' }
        $suffix = if ($artifacts[0].Name -like '*-unsigned.apk') { '-unsigned' } else { '' }
        $out = Join-Path $bin "oly-persona-$flavor$suffix.apk"
        Copy-Item -LiteralPath $artifacts[0].FullName -Destination $out -Force
    } finally {
        $env:ANDROID_HOME, $env:ANDROID_USER_HOME, $env:GRADLE_USER_HOME = $oldSDK, $oldAndroidHome, $oldGradleHome
        Pop-Location
    }
} else {
    $out = Join-Path $bin $(if ($Target -eq 'windows') { 'oly-persona.exe' } else { 'oly-persona' })
    $flags = '-s -w'
    if ($Target -eq 'windows') { $flags += ' -H windowsgui' }
    if ($Server) { $flags += " -X main.defaultServer=$Server" }
    $oldTarget, $oldArch, $oldCgo = $env:GOOS, $env:GOARCH, $env:CGO_ENABLED
    Push-Location (Join-Path $PSScriptRoot 'platform\desktop')
    try {
        $env:GOOS, $env:GOARCH, $env:CGO_ENABLED = $Target, $Arch, '0'
        & go build -mod=readonly -trimpath -ldflags $flags -o $out .
        if ($LASTEXITCODE -ne 0) { throw 'Desktop build failed' }
    } finally {
        $env:GOOS, $env:GOARCH, $env:CGO_ENABLED = $oldTarget, $oldArch, $oldCgo
        Pop-Location
    }
    if ($Target -eq 'linux' -and -not $SkipDeb) {
        & python (Join-Path $PSScriptRoot 'platform\linux\package.py') $Arch
        if ($LASTEXITCODE -ne 0) { throw 'Debian packaging failed' }
    }
}
Get-FileHash -Algorithm SHA256 -LiteralPath $out | Format-List Path,Hash
