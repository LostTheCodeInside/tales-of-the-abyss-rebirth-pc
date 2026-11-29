# package_release.ps1 - the Windows release zip for GitHub. It copies an explicit list of files (the binaries from a
# build folder; the launcher page, the PCSX2 GS resources and shader cache, the docs and the licences from this
# repository), so settings, logs, saves, save states, debug files and anything from the disc never end up in it, and
# writes SHA256SUMS.txt next to it.
# Usage: tools\package_release.ps1 -Version 0.1.0 -Bin <build folder with toa.exe> -SourceUrl https://github.com/<owner>/<repo>
param(
    [Parameter(Mandatory)] [ValidatePattern('^\d+\.\d+\.\d+([-+][0-9A-Za-z.]+)?$')] [string]$Version,
    [Parameter(Mandatory)] [string]$Bin,
    [Parameter(Mandatory)] [ValidatePattern('^https://\S+$')] [string]$SourceUrl  # GPL: where the source is
)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot
$dist = Join-Path $root "dist"
$name = "TalesOfTheAbyss-$Version-win"
$stage = Join-Path $dist $name

$binFiles = "toa.exe", "toa_launcher.exe", "SDL3.dll", "pcsx2gs.dll"
foreach ($b in $binFiles) { if (-not (Test-Path (Join-Path $Bin $b) -PathType Leaf)) { throw "missing $Bin\$b" } }
if (-not (Select-String -Path (Join-Path $root "CHANGELOG.md") -Pattern "^## $([regex]::Escape($Version))\b" -Quiet)) {
    Write-Warning "CHANGELOG.md has no '## $Version' section (rename '## Unreleased')"
}

# stage: published path -> source
$map = [ordered]@{}
foreach ($b in $binFiles) { $map[$b] = Join-Path $Bin $b }
$map["CHANGELOG.md"] = Join-Path $root "CHANGELOG.md"
$map["launcher-ui\CHANGELOG.md"] = Join-Path $root "CHANGELOG.md"
$map["LICENSE"] = Join-Path $root "LICENSE"
$map["PLAYING.md"] = Join-Path $root "docs\PLAYING.md"
$trees = @(@("launcher-ui", "launcher\ui"), @("resources", "thirdparty\pcsx2-gs\resources"),
    @("shadercache", "thirdparty\pcsx2-gs\shadercache"), @("licenses", "licenses"))
foreach ($t in $trees) {
    $src = Join-Path $root $t[1]
    Get-ChildItem $src -File -Recurse | ForEach-Object { $map[$t[0] + $_.FullName.Substring($src.Length)] = $_.FullName }
}
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
foreach ($rel in $map.Keys) {
    $dst = Join-Path $stage $rel
    New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
    Copy-Item -LiteralPath $map[$rel] $dst
}
$readme = (Get-Content (Join-Path $PSScriptRoot "release\README.txt") -Raw).Replace("{VERSION}", $Version).Replace("{SOURCE}", $SourceUrl)
[IO.File]::WriteAllText((Join-Path $stage "README.txt"), ($readme -replace "\r?\n", "`r`n"), (New-Object Text.UTF8Encoding $false))

# exactly these files, nothing else; never a debug file, setting, save or disc file
$expected = @($map.Keys) + "README.txt"
$actual = Get-ChildItem $stage -File -Recurse | ForEach-Object { $_.FullName.Substring($stage.Length + 1) }
$diff = Compare-Object ($expected | Sort-Object) ($actual | Sort-Object)
if ($diff) { throw "unexpected package contents: $($diff | Out-String)" }
$bad = $actual | Where-Object { $_ -match '\.(pdb|ini|log|state|ps2|iso|cue|chd|cvm|elf|irx)$|^(memcards|savedata|states)\\' -and $_ -notlike 'shadercache\*' }
if ($bad) { throw "forbidden files in package: $($bad -join ', ')" }

# zip into a temp file, then swap it in; entry names use '/'
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$zip = Join-Path $dist "$name.zip"
$tmp = Join-Path $dist "$name.partial.zip"
if (Test-Path $tmp) { Remove-Item $tmp -Force }
$archive = [IO.Compression.ZipFile]::Open($tmp, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($rel in $actual | Sort-Object) {
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, (Join-Path $stage $rel), $rel.Replace("\", "/"),
            [IO.Compression.CompressionLevel]::Optimal)
    }
} finally { $archive.Dispose() }
Move-Item $tmp $zip -Force
Remove-Item $stage -Recurse -Force

$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
$sums = Join-Path $dist "SHA256SUMS.txt"
$lines = @()
if (Test-Path $sums) { $lines = @(Get-Content $sums | Where-Object { $_ -and -not $_.EndsWith("  $name.zip") }) }
$lines += "$hash  $name.zip"
[IO.File]::WriteAllText("$sums.tmp", (($lines -join "`n") + "`n"), (New-Object Text.UTF8Encoding $false))
Move-Item "$sums.tmp" $sums -Force
"{0}  {1:N1} MB, {2} files" -f $zip, ((Get-Item $zip).Length / 1MB), $actual.Count
"$sums  $hash"
