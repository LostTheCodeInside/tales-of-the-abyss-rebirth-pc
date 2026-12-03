# release_key.ps1 - the release signing key (ECDSA P-256). The launcher installs an update only when the release's
# SHA256SUMS.txt carries a valid signature by this key (SHA256SUMS.txt.sig, made by tools/sign_release.ps1).
# The private key stays on the maintainer's PC: a file protected with Windows DPAPI for the current Windows user
# (useless on another PC or account) and readable by that user only. Default
# %LOCALAPPDATA%\toa-release\release_key.bin; TOA_RELEASE_KEY picks another file. The key is never a command-line
# argument and is never printed.
# Makes the key if there is none (it never replaces one) and writes its public half to launcher/release_key.inc,
# which is compiled into the launcher.
#   -Backup <file>  also writes the key to <file> encrypted with a passphrase (asked for, never an argument;
#                   PBKDF2-SHA256 600000 rounds, AES-256-CBC, HMAC-SHA256), for a USB stick kept offline: without
#                   the key the launcher cannot install later releases, and the DPAPI file dies with this Windows
#                   account. The key is never written anywhere unencrypted. Keep the passphrase in a password manager.
#   -Restore <file> makes the DPAPI file from such a backup (another PC or a reinstalled Windows).
# Usage: tools\release_key.ps1 [-Backup <file> | -Restore <file>]
param([string]$Backup = "", [string]$Restore = "")
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Core, System.Security
$KeyFile = if ($env:TOA_RELEASE_KEY) { $env:TOA_RELEASE_KEY } else { Join-Path $env:LOCALAPPDATA "toa-release\release_key.bin" }
$IncFile = Join-Path (Split-Path $PSScriptRoot) "launcher\release_key.inc"
$fmt = [System.Security.Cryptography.CngKeyBlobFormat]
$dpapi = [System.Security.Cryptography.ProtectedData]
$scope = [System.Security.Cryptography.DataProtectionScope]::CurrentUser
$entropy = [Text.Encoding]::UTF8.GetBytes("toa-release-signing-key")

# a file for this Windows user only: no inherited access, full control for the owner's SID; written to a temp
# file first and moved into place, so a half-written key never exists
function Write-Private([string]$Path, [byte[]]$Bytes) {
    New-Item -ItemType Directory -Force (Split-Path $Path) | Out-Null
    $tmp = "$Path.tmp"
    [IO.File]::WriteAllBytes($tmp, $Bytes)
    # FAT / exFAT (most USB sticks) have no access lists: nothing to restrict there (the backup is encrypted)
    $format = ([IO.DriveInfo]::new([IO.Path]::GetPathRoot([IO.Path]::GetFullPath($tmp)))).DriveFormat
    if ($format -notin @("FAT", "FAT32", "exFAT")) {
        $sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
        icacls $tmp /inheritance:r /grant:r "*${sid}:F" | Out-Null
        if ($LASTEXITCODE -ne 0) { Remove-Item $tmp -Force; throw "could not restrict access to $tmp" }
    }
    Move-Item $tmp $Path
}

# the backup container: "TOAKEY1" | salt (16) | iv (16) | AES-256-CBC(key blob) | HMAC-SHA256 of all before it
$Magic = [Text.Encoding]::ASCII.GetBytes("TOAKEY1")
function Read-Passphrase([string]$Prompt, [bool]$Twice) {
    $s = Read-Host -AsSecureString $Prompt
    if ($Twice) {
        $again = Read-Host -AsSecureString "Same passphrase again"
        $a = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($s); $b = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($again)
        try { $same = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($a) -ceq [Runtime.InteropServices.Marshal]::PtrToStringBSTR($b) }
        finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($a); [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($b) }
        if (-not $same) { throw "the two passphrases differ" }
    }
    $p = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($s)
    try { $bytes = [Text.Encoding]::UTF8.GetBytes([Runtime.InteropServices.Marshal]::PtrToStringBSTR($p)) }
    finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($p) }
    if ($Twice -and $bytes.Length -lt 12) { throw "use a passphrase of 12 characters or more" }
    return ,$bytes
}
function Get-Keys([byte[]]$Pass, [byte[]]$Salt) {
    $kdf = New-Object System.Security.Cryptography.Rfc2898DeriveBytes($Pass, $Salt, 600000, [System.Security.Cryptography.HashAlgorithmName]::SHA256)
    $k = $kdf.GetBytes(64); $kdf.Dispose()
    return ,$k # 0..31 AES, 32..63 HMAC
}
function Protect-Backup([byte[]]$Blob, [byte[]]$Pass) {
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    $salt = New-Object byte[] 16; $rng.GetBytes($salt)
    $k = Get-Keys $Pass $salt
    $aes = [System.Security.Cryptography.Aes]::Create(); $aes.Key = $k[0..31]; $aes.GenerateIV()
    $enc = $aes.CreateEncryptor().TransformFinalBlock($Blob, 0, $Blob.Length)
    $body = [byte[]]($Magic + $salt + $aes.IV + $enc)
    $mac = (New-Object System.Security.Cryptography.HMACSHA256(,[byte[]]$k[32..63])).ComputeHash($body)
    [Array]::Clear($k, 0, $k.Length); $aes.Dispose()
    return ,[byte[]]($body + $mac)
}
function Unprotect-Backup([byte[]]$Data, [byte[]]$Pass) {
    if ($Data.Length -lt 7 + 32 + 16 + 32 -or [Text.Encoding]::ASCII.GetString($Data, 0, 7) -ne "TOAKEY1") { throw "not a key backup" }
    $body = $Data[0..($Data.Length - 33)]; $mac = $Data[($Data.Length - 32)..($Data.Length - 1)]
    $k = Get-Keys $Pass ([byte[]]$Data[7..22])
    $want = (New-Object System.Security.Cryptography.HMACSHA256(,[byte[]]$k[32..63])).ComputeHash([byte[]]$body)
    $diff = 0; for ($i = 0; $i -lt 32; $i++) { $diff = $diff -bor ($want[$i] -bxor $mac[$i]) }
    if ($diff -ne 0) { [Array]::Clear($k, 0, $k.Length); throw "wrong passphrase or a damaged backup" }
    $aes = [System.Security.Cryptography.Aes]::Create(); $aes.Key = $k[0..31]; $aes.IV = [byte[]]$Data[23..38]
    $enc = [byte[]]$Data[39..($Data.Length - 33)]
    $blob = $aes.CreateDecryptor().TransformFinalBlock($enc, 0, $enc.Length)
    [Array]::Clear($k, 0, $k.Length); $aes.Dispose()
    return ,$blob
}

if ($Restore) {
    if (Test-Path $KeyFile) { throw "there is a key at $KeyFile already; move it away first" }
    $pass = Read-Passphrase "Passphrase of the backup" $false
    $blob = Unprotect-Backup ([IO.File]::ReadAllBytes($Restore)) $pass
    [Array]::Clear($pass, 0, $pass.Length)
    $key = [System.Security.Cryptography.CngKey]::Import($blob, $fmt::EccPrivateBlob) # refuses anything else
    Write-Private $KeyFile ($dpapi::Protect($blob, $entropy, $scope))
    "key: $KeyFile (restored from $Restore)"
} elseif (Test-Path $KeyFile) {
    $blob = $dpapi::Unprotect([IO.File]::ReadAllBytes($KeyFile), $entropy, $scope)
    $key = [System.Security.Cryptography.CngKey]::Import($blob, $fmt::EccPrivateBlob)
    "key: $KeyFile (existing)"
} else {
    $p = New-Object System.Security.Cryptography.CngKeyCreationParameters
    $p.ExportPolicy = [System.Security.Cryptography.CngExportPolicies]::AllowPlaintextExport
    # no name: a key that lives only in this process (PowerShell would pass $null as "", a stored key)
    $key = [System.Security.Cryptography.CngKey]::Create([System.Security.Cryptography.CngAlgorithm]::ECDsaP256, [NullString]::Value, $p)
    $blob = $key.Export($fmt::EccPrivateBlob)
    Write-Private $KeyFile ($dpapi::Protect($blob, $entropy, $scope))
    "key: $KeyFile (new: back it up with -Backup to a drive kept offline)"
}
if ($Backup) {
    if (Test-Path $Backup) { throw "$Backup exists already" }
    $pass = Read-Passphrase "Passphrase for the backup (12+ characters; keep it in a password manager)" $true
    $data = Protect-Backup $blob $pass
    $check = Unprotect-Backup $data $pass # the backup opens again before it is trusted
    [Array]::Clear($pass, 0, $pass.Length)
    if ([Convert]::ToBase64String($check) -ne [Convert]::ToBase64String($blob)) { throw "the backup did not read back" }
    [Array]::Clear($check, 0, $check.Length)
    Write-Private $Backup $data
    "backup: $Backup (encrypted with the passphrase: keep it offline)"
}
if ($blob) { [Array]::Clear($blob, 0, $blob.Length) }

$pub = $key.Export($fmt::EccPublicBlob) # BCRYPT_ECCPUBLIC_BLOB: magic ECS1, 32, X, Y
if ($pub.Length -ne 72) { throw "unexpected public key blob ($($pub.Length) bytes)" }
$rows = for ($i = 0; $i -lt 72; $i += 12) { "    " + (($pub[$i..($i + 11)] | ForEach-Object { "0x{0:X2}" -f $_ }) -join ", ") + "," }
$text = "// The public half of the release signing key (BCRYPT_ECCPUBLIC_BLOB: `"ECS1`", 32, X, Y; ECDSA P-256), written by`n" +
        "// tools/release_key.ps1. The launcher installs only releases whose SHA256SUMS.txt is signed with its private half.`n" +
        "static const unsigned char kReleaseKey[72] = {`n" + ($rows -join "`n") + "`n};`n"
[IO.File]::WriteAllText("$IncFile.tmp", $text, (New-Object Text.UTF8Encoding $false))
Move-Item "$IncFile.tmp" $IncFile -Force
"public key: $IncFile"
