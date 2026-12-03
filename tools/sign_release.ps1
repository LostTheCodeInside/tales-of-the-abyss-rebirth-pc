# sign_release.ps1 - signs dist\SHA256SUMS.txt with the release key (tools/release_key.ps1: a DPAPI file for this
# Windows user, %LOCALAPPDATA%\toa-release\release_key.bin or TOA_RELEASE_KEY) into dist\SHA256SUMS.txt.sig: base64
# of the 64-byte ECDSA P-256 signature (r then s) of the file's bytes. The launcher installs a release only with
# this signature, so upload the .sig with the other assets.
# It then checks the signature with the public key compiled into the launcher (launcher/release_key.inc): a key
# that does not match it would make every update fail. package_release.ps1 runs it at its end.
# Usage: tools\sign_release.ps1 [-Dist <folder>]
param([string]$Dist = (Join-Path (Split-Path $PSScriptRoot) "dist"))
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Core, System.Security
$KeyFile = if ($env:TOA_RELEASE_KEY) { $env:TOA_RELEASE_KEY } else { Join-Path $env:LOCALAPPDATA "toa-release\release_key.bin" }
$sums = Join-Path $Dist "SHA256SUMS.txt"
if (-not (Test-Path $sums)) { throw "missing $sums" }
if (-not (Test-Path $KeyFile)) { throw "no signing key at $KeyFile (tools\release_key.ps1 makes one)" }
$fmt = [System.Security.Cryptography.CngKeyBlobFormat]
$entropy = [Text.Encoding]::UTF8.GetBytes("toa-release-signing-key")
$blob = [System.Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($KeyFile), $entropy,
    [System.Security.Cryptography.DataProtectionScope]::CurrentUser)
$key = [System.Security.Cryptography.CngKey]::Import($blob, $fmt::EccPrivateBlob)
[Array]::Clear($blob, 0, $blob.Length)
$data = [IO.File]::ReadAllBytes($sums)
$signer = New-Object System.Security.Cryptography.ECDsaCng($key)
$signer.HashAlgorithm = [System.Security.Cryptography.CngAlgorithm]::Sha256
$sig = $signer.SignData($data)
if ($sig.Length -ne 64) { throw "unexpected signature size $($sig.Length)" }

# check it the way the launcher will
$inc = Join-Path (Split-Path $PSScriptRoot) "launcher\release_key.inc"
$pub = [byte[]]([regex]::Matches(((Get-Content $inc -Raw) -replace '(?m)//.*$', ''), "0x([0-9A-Fa-f]{2})") | ForEach-Object { [Convert]::ToByte($_.Groups[1].Value, 16) })
if ($pub.Length -ne 72) { throw "launcher\release_key.inc does not hold a 72-byte public key" }
if (-not ($pub[8..71] | Where-Object { $_ -ne 0 })) { throw "launcher\release_key.inc is the placeholder: run tools\release_key.ps1 and rebuild the launcher" }
$checker = New-Object System.Security.Cryptography.ECDsaCng([System.Security.Cryptography.CngKey]::Import($pub, $fmt::EccPublicBlob))
$checker.HashAlgorithm = [System.Security.Cryptography.CngAlgorithm]::Sha256
if (-not $checker.VerifyData($data, $sig)) { throw "the key $KeyFile is not the one in launcher\release_key.inc: launchers would refuse this release" }

$out = Join-Path $Dist "SHA256SUMS.txt.sig"
[IO.File]::WriteAllText("$out.tmp", [Convert]::ToBase64String($sig) + "`n", (New-Object Text.UTF8Encoding $false))
Move-Item "$out.tmp" $out -Force
"$out  (signed $($data.Length) bytes of SHA256SUMS.txt)"
