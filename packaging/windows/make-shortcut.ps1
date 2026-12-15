# Creates a Start Menu shortcut. `cmake --install` runs it on Windows (see
# CMakeLists.txt next to this file); it isn't meant to be run by hand, though it
# can be:
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File make-shortcut.ps1 `
#       -Shortcut "$env:APPDATA\Microsoft\Windows\Start Menu\Programs\Scratter.lnk" `
#       -Target "$env:LOCALAPPDATA\Programs\Scratter\am-ui.exe" -Description "..." `
#       -AppUserModelId "scratter.app"
#
# The icon is the target's own (am-ui.rc puts it in am-ui.exe), and the program
# starts in its own folder.
#
# -AppUserModelId is written into the shortcut as System.AppUserModel.ID. The
# programs set the same ID on themselves (src/pal/win32/app_user_model_id.hpp),
# and Windows names and draws a program with the shortcut that has its ID: the
# media flyout shows "Scratter" and its icon instead of "Unknown app", and the
# taskbar groups the window with the shortcut. The ID must match that header's.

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
