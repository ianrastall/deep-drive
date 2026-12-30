# Makes DeepDriveSetup.exe and the portable zip, from a Release build that passed its tests.
# -Trial makes DeepDriveTestSetup.exe instead: another name and identity, for trying out.
[CmdletBinding()]
param([switch]$Trial, [string]$Program, [string]$Out)
$ErrorActionPreference = 'Stop'
$base = (Resolve-Path "$PSScriptRoot\..").Path
$bin = "$base\build\windows-clang-release"
if (!$Out) { $Out = $base }
if ($Program -and !$Trial) { throw '-Program is for trials only.' }
if (!$Program) {
    & pwsh -NoProfile -File "$base\..\build.ps1" deep-drive Release
    if ($LASTEXITCODE) { throw 'The build or its tests failed.' }
    $Program = "$bin\file-db.exe"
}
$version = (Get-Item -LiteralPath $Program).VersionInfo.ProductVersion
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw 'No version.' }

$stage = "$base\build\payload-$([guid]::NewGuid())"
New-Item -ItemType Directory -Path "$stage\licences" | Out-Null
Copy-Item -LiteralPath $Program, "$bin\fdb.exe", "$base\README.md" -Destination $stage
Copy-Item -LiteralPath "$base\LICENSE" -Destination "$stage\LICENSE.txt"
Copy-Item -LiteralPath "$base\third_party\pcre2\LICENCE.md" -Destination "$stage\licences\PCRE2-LICENCE.md"
Copy-Item -LiteralPath "$base\third_party\blake3\LICENSE_CC0" -Destination "$stage\licences\BLAKE3-LICENCE.txt"

$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe") |
    Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (!$iscc) { throw 'Inno Setup 6 is needed.' }
$defines = @("/DVersion=$version", "/DPayload=$stage")
if ($Trial) { $defines += '/DTest' }
& $iscc /Q "/O$Out" @defines "$PSScriptRoot\DeepDrive.iss"
if ($LASTEXITCODE) { throw 'The installer could not be made.' }
if ($Trial) { "$Out\DeepDriveTestSetup.exe"; return }

# The portable one has one file more, which makes it that.
Copy-Item -LiteralPath "$PSScriptRoot\portable.txt" -Destination $stage
$zip = "$Out\deep-drive-$version-win-x64.zip"
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
    foreach ($f in Get-ChildItem -LiteralPath $stage -Recurse -File) {
        $name = 'Deep Drive/' + $f.FullName.Substring($stage.Length + 1).Replace('\', '/')
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $f.FullName, $name, 'Optimal') | Out-Null
    }
} finally { $archive.Dispose() }
"$Out\DeepDriveSetup.exe"
$zip
