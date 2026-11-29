[CmdletBinding()]
param(
    [string]$Python
)

$ErrorActionPreference = 'Stop'
$compiler = (Get-Command tectonic -CommandType Application).Source

if (-not $Python) {
    $compilerDirectory = Split-Path -Parent $compiler
    $dependenciesDirectory = Split-Path -Parent (Split-Path -Parent $compilerDirectory)
    $bundledPython = Join-Path $dependenciesDirectory 'python/python.exe'
    $Python = if (Test-Path -LiteralPath $bundledPython -PathType Leaf) { $bundledPython } else { 'python' }
}
$Python = (Get-Command $Python -CommandType Application).Source

$previousCache = $env:TECTONIC_CACHE_DIR
Push-Location -LiteralPath $PSScriptRoot
try {
    & $Python reproduce.py
    if ($LASTEXITCODE -ne 0) {
        throw "Evidence generation failed with exit code $LASTEXITCODE."
    }

    $env:TECTONIC_CACHE_DIR = Join-Path $PSScriptRoot 'build\tex-cache'
    & $compiler --untrusted --outdir build manuscript.tex
    if ($LASTEXITCODE -ne 0) {
        throw "PDF generation failed with exit code $LASTEXITCODE."
    }

    Get-Item -LiteralPath 'build\manuscript.pdf'
}
finally {
    $env:TECTONIC_CACHE_DIR = $previousCache
    Pop-Location
}

