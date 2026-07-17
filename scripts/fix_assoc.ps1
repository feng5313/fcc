#Requires -Version 5.1
# fix_assoc.ps1 - Clean up broken icc file associations
$ErrorActionPreference = 'Continue'

$iccImageExts = @('.jpg','.jpeg','.png','.gif','.webp','.bmp','.tga','.tif','.tiff','.ico','.svg','.pcx')
$iccVideoExts = @('.mp4','.mkv','.avi','.mov','.wmv','.flv','.webm','.m4v','.mpg','.mpeg','.ts','.m2ts','.3gp','.vob','.ogv','.mts')
$iccMusicExts = @('.mp3','.flac','.wav','.ogg','.oga','.m4a','.aac','.opus','.wma','.ape','.mka','.aiff','.aif','.amr','.mid','.midi','.ac3','.dts','.alac','.caf')
$allIccExts = $iccImageExts + $iccVideoExts + $iccMusicExts
$iccProgIds = @('icc.image', 'icc.video', 'icc.music')

Write-Host "=== icc file association cleanup ===" -ForegroundColor Cyan

# Step 1: Unlock and delete UserChoice keys
Write-Host "[1/4] Cleaning UserChoice keys..." -ForegroundColor Yellow
$cleanedCount = 0
foreach ($ext in $allIccExts) {
    $ucRelPath = "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$ext\UserChoice"
    try {
        $ucKey = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey($ucRelPath, $false)
        if (-not $ucKey) { continue }
        $progid = $ucKey.GetValue('Progid')
        $ucKey.Close()
        if ($progid -and ($iccProgIds -contains $progid)) {
            Write-Host "  $ext -> $progid ..." -NoNewline
            # Step 1a: Take ownership
            $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey($ucRelPath, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, [System.Security.AccessControl.RegistryRights]::TakeOwnership)
            if ($key) {
                $acl = $key.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Owner)
                $me = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
                $sid = ([System.Security.Principal.WindowsIdentity]::GetCurrent()).User
                $acl.SetOwner($sid)
                $key.SetAccessControl($acl)
                $key.Close()
            }
            # Step 1b: Reset DACL
            $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey($ucRelPath, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree, [System.Security.AccessControl.RegistryRights]::ChangePermissions)
            if ($key) {
                $acl = $key.GetAccessControl()
                $acl.GetAccessRules($true, $true, [System.Security.Principal.NTAccount]) | ForEach-Object { $acl.RemoveAccessRule($_) | Out-Null }
                $me = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
                $rule = New-Object System.Security.AccessControl.RegistryAccessRule($me, [System.Security.AccessControl.RegistryRights]::FullControl, [System.Security.AccessControl.AccessControlType]::Allow)
                $acl.AddAccessRule($rule)
                $key.SetAccessControl($acl)
                $key.Close()
            }
            # Step 1c: Delete UserChoice subkey
            $parentPath = "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$ext"
            $parent = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey($parentPath, $true)
            if ($parent) {
                try { $parent.DeleteSubKey('UserChoice', $false); Write-Host " DONE" -ForegroundColor Green; $cleanedCount++ }
                catch { Write-Host " DEL FAIL" -ForegroundColor Red }
                $parent.Close()
            }
        }
    } catch { Write-Host "  $ext ERR: $($_.Exception.Message)" -ForegroundColor Red }
}
Write-Host "  Cleaned $cleanedCount UserChoice keys" -ForegroundColor Green

# Step 2: Clear Classes ext default values
Write-Host "[2/4] Clearing ext->ProgID mappings..." -ForegroundColor Yellow
$clsCount = 0
foreach ($ext in $allIccExts) {
    try {
        $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey("Software\Classes\$ext", $true)
        if ($key) {
            $v = $key.GetValue('')
            if ($v -and ($iccProgIds -contains $v)) { $key.SetValue('', ''); $clsCount++ }
            $key.Close()
        }
    } catch {}
}
Write-Host "  Cleared $clsCount mappings" -ForegroundColor Green

# Step 3: Remove OpenWithProgIDs entries
Write-Host "[3/4] Cleaning OpenWithProgIDs..." -ForegroundColor Yellow
$owpCount = 0
foreach ($ext in $allIccExts) {
    try {
        $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey("Software\Classes\$ext\OpenWithProgIDs", $true)
        if ($key) {
            foreach ($p in $iccProgIds) { if ($null -ne $key.GetValue($p)) { $key.DeleteValue($p, $false); $owpCount++ } }
            $key.Close()
        }
    } catch {}
}
Write-Host "  Cleaned $owpCount entries" -ForegroundColor Green

# Step 4: Delete ProgID registrations
Write-Host "[4/4] Deleting ProgID registrations..." -ForegroundColor Yellow
foreach ($p in $iccProgIds) {
    try { [Microsoft.Win32.Registry]::CurrentUser.DeleteSubKeyTree("Software\Classes\$p", $false); Write-Host "  Deleted $p" -ForegroundColor Green }
    catch { Write-Host "  $p not found" -ForegroundColor Gray }
}

# Notify shell
Add-Type -Namespace Win32 -Name Shell -MemberDefinition '[System.Runtime.InteropServices.DllImport("shell32.dll")] public static extern void SHChangeNotify(int wEventId, int uFlags, IntPtr dwItem1, IntPtr dwItem2);'
[Win32.Shell]::SHChangeNotify(0x08000000, 0, [IntPtr]::Zero, [IntPtr]::Zero)
Write-Host "=== Done! Shell notified. ===" -ForegroundColor Cyan
