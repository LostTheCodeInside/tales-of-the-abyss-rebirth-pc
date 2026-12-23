# package_release.ps1 - the Windows release zip for GitHub. It copies an explicit list of files (the binaries from a
# build folder; the launcher page, the PCSX2 GS resources and shader cache, the docs and the licences from this
# repository), so settings, logs, saves, save states, debug files and anything from the disc never end up in it, and
# writes SHA256SUMS.txt next to it, with update-manifest.txt (every file the launcher's updater replaces, with its
# SHA-256) listed in it, and signs SHA256SUMS.txt (sign_release.ps1). Upload the zip, SHA256SUMS.txt,
# SHA256SUMS.txt.sig and update-manifest.txt as the release's assets.
# Usage: tools\package_release.ps1 -Version 0.1.0 -Bin <folder with the programs and DLLs> -SourceUrl https://github.com/<owner>/<repo>
param(
    [Parameter(Mandatory)] [ValidatePattern('^\d+\.\d+\.\d+([-+][0-9A-Za-z.]+)?$')] [string]$Version,
    [Parameter(Mandatory)] [string]$Bin,
    [Parameter(Mandatory)] [ValidatePattern('^https://\S+$')] [string]$SourceUrl, # GPL: where the source is
    # Puts recomplauncher.json (start toa_launcher.exe: the hint launchers that install from GitHub releases, such as
    # Quiver, read) in the zip. Only once no launcher in use refuses it: the in-app updater of 0.2.0 and older takes
    # no top-level file it does not know, so a zip with it would not update them. The repository root has the file
    # either way, and Quiver picks toa_launcher.exe without it on Windows.
    [switch]$QuiverHint
)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot
$dist = Join-Path $root "dist"
$name = "TalesOfTheAbyss-$Version-win"
$stage = Join-Path $dist $name

$binFiles = "toa.exe", "toa_jp.exe", "toa_launcher.exe", "SDL3.dll", "pcsx2gs.dll" # toa_jp.exe: the Japanese release
foreach ($b in $binFiles) { if (-not (Test-Path (Join-Path $Bin $b) -PathType Leaf)) { throw "missing $Bin\$b" } }
# The launcher's updater refuses a package whose CHANGELOG.md does not name the release's version first.
if (-not (Select-String -Path (Join-Path $root "CHANGELOG.md") -Pattern "^## $([regex]::Escape($Version))\b" -Quiet)) {
    throw "CHANGELOG.md has no '## $Version' section (rename '## Unreleased')"
}

# the launcher must carry the real public key (not the placeholder), and the packaged toa_launcher.exe must be the
# one built with it: a release whose launcher can't check later updates is refused here, before anything is written
$inc = Join-Path (Split-Path $PSScriptRoot) "launcher\release_key.inc"
$pub = [byte[]]([regex]::Matches(((Get-Content $inc -Raw) -replace '(?m)//.*$', ''), "0x([0-9A-Fa-f]{2})") | ForEach-Object { [Convert]::ToByte($_.Groups[1].Value, 16) })
if ($pub.Length -ne 72 -or [Text.Encoding]::ASCII.GetString($pub, 0, 4) -ne "ECS1") { throw "launcher\release_key.inc does not hold a 72-byte public key" }
if (-not ($pub[8..71] | Where-Object { $_ -ne 0 })) { throw "launcher\release_key.inc is the placeholder: run tools\release_key.ps1 and rebuild the launcher" }
$exeHex = [BitConverter]::ToString([IO.File]::ReadAllBytes((Join-Path $Bin "toa_launcher.exe")))
if ($exeHex.IndexOf([BitConverter]::ToString($pub), [StringComparison]::Ordinal) -lt 0) {
    throw "$Bin\toa_launcher.exe was not built with the key in launcher\release_key.inc: rebuild it"
}

# the updater compares the version compiled into the launcher: a build that skipped cmake can keep an older one
$launcher = Get-Item (Join-Path $Bin "toa_launcher.exe")
$stamp = $launcher.VersionInfo.FileVersion
$number = $Version -replace '[-+].*$', ''
$body = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($launcher.FullName))
if ($stamp -ne $number -or $body.IndexOf("`0$number`0", [StringComparison]::Ordinal) -lt 0) {
    throw "$Bin\toa_launcher.exe is stamped $stamp, not ${number}: run cmake on its build folder and rebuild it"
}

# no build machine folder in the programs (pdb paths come from /pdbaltpath:%_PDB%, toolchain-clang-cl.cmake)
foreach ($b in $binFiles) {
    $text = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes((Join-Path $Bin $b)))
    $leak = [regex]::Match($text, '(/home/|/Users/|[A-Za-z]:\\Users\\)[ -~]{0,60}')
    if ($leak.Success) { throw "$b holds a build machine path: $($leak.Value)" }
}

# stage: published path -> source
$map = [ordered]@{}
foreach ($b in $binFiles) { $map[$b] = Join-Path $Bin $b }
$map["CHANGELOG.md"] = Join-Path $root "CHANGELOG.md"
$map["launcher-ui\CHANGELOG.md"] = Join-Path $root "CHANGELOG.md"
$map["LICENSE"] = Join-Path $root "LICENSE"
$map["PLAYING.md"] = Join-Path $root "docs\PLAYING.md"
if ($QuiverHint) { $map["recomplauncher.json"] = Join-Path $root "recomplauncher.json" }
$trees = @(@("launcher-ui", "launcher\ui"), @("resources", "thirdparty\pcsx2-gs\resources"),
    @("shadercache", "thirdparty\pcsx2-gs\shadercache"), @("licenses", "licenses"), @("models", "models"))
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

# update-manifest.txt: "<sha256>  <path>" for every file but the shader cache (an update keeps the player's), '/' paths
$manifest = Join-Path $dist "update-manifest.txt"
$rows = foreach ($rel in $actual | Where-Object { $_ -notlike 'shadercache\*' } | Sort-Object) {
    "{0}  {1}" -f (Get-FileHash (Join-Path $stage $rel) -Algorithm SHA256).Hash.ToLower(), $rel.Replace("\", "/")
}
[IO.File]::WriteAllText("$manifest.tmp", (($rows -join "`n") + "`n"), (New-Object Text.UTF8Encoding $false))
Move-Item "$manifest.tmp" $manifest -Force
Remove-Item $stage -Recurse -Force

$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
$sums = Join-Path $dist "SHA256SUMS.txt"
$lines = @()
if (Test-Path $sums) { $lines = @(Get-Content $sums | Where-Object { $_ -and -not $_.EndsWith("  $name.zip") -and -not $_.EndsWith("  update-manifest.txt") }) }
$lines += "$hash  $name.zip"
$lines += "$((Get-FileHash $manifest -Algorithm SHA256).Hash.ToLower())  update-manifest.txt"
[IO.File]::WriteAllText("$sums.tmp", (($lines -join "`n") + "`n"), (New-Object Text.UTF8Encoding $false))
Move-Item "$sums.tmp" $sums -Force
"{0}  {1:N1} MB, {2} files" -f $zip, ((Get-Item $zip).Length / 1MB), $actual.Count
"$sums  $hash"

# the signature the launcher checks before it installs anything (needs the release key: tools\release_key.ps1)
$key = if ($env:TOA_RELEASE_KEY) { $env:TOA_RELEASE_KEY } else { Join-Path $env:LOCALAPPDATA "toa-release\release_key.bin" }
if (Test-Path $key) { & (Join-Path $PSScriptRoot "sign_release.ps1") -Dist $dist }
else { Write-Warning "no release key at ${key}: SHA256SUMS.txt is not signed, launchers will not install this release by themselves" }
