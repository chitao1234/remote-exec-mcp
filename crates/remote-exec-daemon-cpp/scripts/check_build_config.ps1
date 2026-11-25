param(
    [Parameter(Mandatory = $true)][string]$Stamp,
    [Parameter(Mandatory = $true)][string]$InputFile
)

$ErrorActionPreference = 'Stop'
$stampPath = [System.IO.Path]::GetFullPath($Stamp)
$buildDir = [System.IO.Path]::GetDirectoryName($stampPath)
$incoming = [System.IO.File]::ReadAllBytes($InputFile)

if ([System.IO.File]::Exists($stampPath)) {
    $previous = [System.IO.File]::ReadAllBytes($stampPath)
    if ([System.Convert]::ToBase64String($previous) -ceq [System.Convert]::ToBase64String($incoming)) {
        exit 0
    }
    throw "Build configuration differs in $buildDir. Use a new BUILD_DIR or clean this directory."
}

$objDir = [System.IO.Path]::Combine($buildDir, 'obj')
if ([System.IO.Directory]::Exists($objDir) -and
    (Get-ChildItem -LiteralPath $objDir -Force | Select-Object -First 1)) {
    throw "Existing build outputs in $buildDir have no build configuration. Use a new BUILD_DIR or clean this directory."
}

[System.IO.Directory]::CreateDirectory($buildDir) | Out-Null
$stream = [System.IO.File]::Open(
    $stampPath,
    [System.IO.FileMode]::CreateNew,
    [System.IO.FileAccess]::Write
)
try {
    $stream.Write($incoming, 0, $incoming.Length)
} finally {
    $stream.Dispose()
}
