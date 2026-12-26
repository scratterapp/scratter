# Creates a Start Menu shortcut. -AppUserModelId must match src/pal/win32/app_user_model_id.hpp, or
# the media flyout shows "Unknown app".

param(
    [Parameter(Mandatory)] [string] $Shortcut,
    [Parameter(Mandatory)] [string] $Target,
    [string] $Description = '',
    [string] $AppUserModelId = ''
)

$ErrorActionPreference = 'Stop'

New-Item -ItemType Directory -Force (Split-Path $Shortcut) | Out-Null
$link = (New-Object -ComObject WScript.Shell).CreateShortcut($Shortcut)
$link.TargetPath = $Target
$link.WorkingDirectory = Split-Path $Target
$link.IconLocation = "$Target,0"
$link.Description = $Description
$link.Save()

if ($AppUserModelId) {
    # WScript.Shell can't set shell properties, so go through IPropertyStore.
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;

public static class ShortcutProps {
    [StructLayout(LayoutKind.Sequential)]
    struct PropertyKey { public Guid fmtid; public uint pid; }

    [StructLayout(LayoutKind.Explicit)]
    struct PropVariant {
        [FieldOffset(0)] public ushort vt;
        [FieldOffset(8)] public IntPtr pointer;
    }

    [ComImport, Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99"),
     InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPropertyStore {
        void GetCount(out uint count);
        void GetAt(uint index, out PropertyKey key);
        void GetValue(ref PropertyKey key, out PropVariant value);
        void SetValue(ref PropertyKey key, ref PropVariant value);
        void Commit();
    }

    [ComImport, Guid("00021401-0000-0000-C000-000000000046")]
    class ShellLink { }

    [DllImport("ole32.dll")]
    static extern int PropVariantClear(ref PropVariant value);

    public static void SetAppUserModelId(string path, string id) {
        var file = (IPersistFile)new ShellLink();
        file.Load(path, 2); // STGM_READWRITE
        var store = (IPropertyStore)file;
        // PKEY_AppUserModel_ID
        var key = new PropertyKey {
            fmtid = new Guid("9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3"), pid = 5 };
        // VT_LPWSTR
        var value = new PropVariant { vt = 31, pointer = Marshal.StringToCoTaskMemUni(id) };
        try {
            store.SetValue(ref key, ref value);
            store.Commit();
            file.Save(path, true);
        } finally {
            PropVariantClear(ref value);
        }
    }
}
'@
    [ShortcutProps]::SetAppUserModelId($Shortcut, $AppUserModelId)
}
