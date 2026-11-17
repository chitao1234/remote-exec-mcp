param(
    [Parameter(Mandatory = $true)][string]$OutputStamp,
    [Parameter(Mandatory = $true)][string]$InputFile,
    [Parameter(Mandatory = $true)][string]$OutputsFile
)

$ErrorActionPreference = 'Stop'
$stamp = [System.IO.Path]::GetFullPath($OutputStamp)
$incoming = [System.IO.File]::ReadAllBytes($InputFile)
if ([System.IO.File]::Exists($stamp)) {
    $previous = [System.IO.File]::ReadAllBytes($stamp)
    if ([System.Convert]::ToBase64String($previous) -ceq [System.Convert]::ToBase64String($incoming)) {
        exit 0
    }
}

# NMAKE supplies literal flags/source lists in an inline file, never in a
# second layer of shell quoting. This script only invalidates named outputs;
# it does not interpret compiler options or select a build configuration.
foreach ($output in [System.IO.File]::ReadAllLines($OutputsFile, [System.Text.Encoding]::Default)) {
    if ($output.Length -ne 0) {
        [System.IO.File]::Delete([System.IO.Path]::GetFullPath($output))
    }
}
[System.IO.Directory]::CreateDirectory([System.IO.Path]::GetDirectoryName($stamp)) | Out-Null
[System.IO.File]::WriteAllBytes($stamp, $incoming)
