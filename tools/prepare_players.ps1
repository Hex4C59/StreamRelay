# Run with PowerShell 7. Only unpack pinned archives into the local player cache.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (-not [IO.Path]::IsPathFullyQualified([string]$env:CACHE_ROOT)) { throw 'Set CACHE_ROOT to an absolute path first.' }
$cache = Join-Path $env:CACHE_ROOT 'Packages/StreamRelay/players'

function Get-VerifiedArchive {
    param([string]$Url, [string]$Algorithm, [string]$Expected)

    $archive = Join-Path $cache ([IO.Path]::GetFileName($Url))
    $download = -not (Test-Path -LiteralPath $archive -PathType Leaf)
    $file = $archive
    if ($download) {
        $file = "$archive.$([guid]::NewGuid()).part"
    }
    try {
        if ($download) {
            Write-Host "Downloading $Url"
            Invoke-WebRequest -Uri $Url -OutFile $file -TimeoutSec 180
        }
        $hash = (Get-FileHash -LiteralPath $file -Algorithm $Algorithm).Hash
        if ($Algorithm -eq 'SHA512') {
            $hash = [Convert]::ToBase64String([Convert]::FromHexString($hash))
        }
        if ($hash -cne $Expected) {
            throw "$Algorithm mismatch for $archive (expected $Expected, got $hash)."
        }
        if ($download) {
            [IO.File]::Move($file, $archive)
        }
        return $archive
    }
    finally {
        if ($download -and (Test-Path -LiteralPath $file)) {
            Remove-Item -LiteralPath $file
        }
    }
}

try {
    [IO.Directory]::CreateDirectory($cache) | Out-Null
    $vlcZip = Get-VerifiedArchive 'https://get.videolan.org/vlc/3.0.24/win64/vlc-3.0.24-win64.zip' SHA256 'FCF30850371AD10C9373CC4F0F4501E7DEE49E3E9AE9F20C72FB2661A1CA6323'
    $flvTar = Get-VerifiedArchive 'https://registry.npmjs.org/flv.js/-/flv.js-1.6.2.tgz' SHA512 'xre4gUbX1MPtgQRKj2pxJENp/RnaHaxYvy3YToVVCrSmAWUu85b9mug6pTXF6zakUjNP2lFWZ1rkSX7gxhB/2A=='
    $vlc = Join-Path $cache 'vlc-3.0.24'
    $flv = Join-Path $cache 'flv.js-1.6.2'
    if (-not (Test-Path -LiteralPath $vlc)) {
        [IO.Compression.ZipFile]::ExtractToDirectory($vlcZip, $cache)
    }
    foreach ($part in 'libvlc.dll', 'libvlccore.dll', 'plugins') {
        if (-not (Test-Path -LiteralPath (Join-Path $vlc $part))) {
            throw "Incomplete VLC extraction at $vlc (missing $part)."
        }
    }
    [IO.Directory]::CreateDirectory($flv) | Out-Null
    if (-not (Get-ChildItem -LiteralPath $flv -Force | Select-Object -First 1)) {
        # MSYS tar treats a drive letter followed by ':' as a remote archive.
        & "$env:SystemRoot\System32\tar.exe" -xzf $flvTar -C $flv
        if ($LASTEXITCODE) { throw "tar failed to extract $flvTar (exit $LASTEXITCODE)." }
    }
    $scriptPath = Join-Path $flv 'package/dist/flv.min.js'
    if (-not (Test-Path -LiteralPath $scriptPath -PathType Leaf)) {
        throw "Incomplete flv.js extraction (missing $scriptPath)."
    }
    Write-Host "VLC    $vlc"
    Write-Host "flv.js $scriptPath"
}
catch {
    [Console]::Error.WriteLine("Player preparation failed. $($_.Exception.Message)")
    exit 1
}
