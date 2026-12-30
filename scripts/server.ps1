[CmdletBinding()]
param (
    [ValidateSet('windows','linux')] [string]$Target = 'windows',
    [ValidateSet('amd64','arm64')] [string]$Arch = 'amd64',
    [switch]$ReuseWeb
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$oldOS, $oldArch, $oldCgo = $env:GOOS, $env:GOARCH, $env:CGO_ENABLED
Push-Location $root
try {
    if (-not $ReuseWeb) {
        Push-Location frontend
        try {
            pnpm install --frozen-lockfile
            if ($LASTEXITCODE -ne 0) {throw 'Dependency installation failed'}
            pnpm run typecheck
            if ($LASTEXITCODE -ne 0) {throw 'Frontend type check failed'}
            pnpm run build
            if ($LASTEXITCODE -ne 0) {throw 'Frontend build failed'}
        } finally {Pop-Location}
    }
    if (-not (Test-Path -LiteralPath 'frontend/dist/index.html')) {throw 'Build frontend/dist first'}
    $env:GOOS, $env:GOARCH, $env:CGO_ENABLED = $Target, $Arch, '0'
    $suffix = if ($Target -eq 'windows') {'.exe'} else {''}
    $output = Join-Path $root "bin/server/$Target-$Arch"
    New-Item -Path $output -ItemType Directory -Force | Out-Null
    $binary = Join-Path $output "olyd$suffix"
    go build -mod=readonly -tags bundle -trimpath -buildvcs=false -ldflags '-s -w' -o $binary .
    if ($LASTEXITCODE -ne 0) {throw 'Server build failed'}
    Get-FileHash -Algorithm SHA256 -LiteralPath $binary
} finally {
    $env:GOOS, $env:GOARCH, $env:CGO_ENABLED = $oldOS, $oldArch, $oldCgo
    Pop-Location
}
