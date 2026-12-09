# Builds PowerSelector.Native.dll, the P/Invoke helper the tray script loads.
# Rebuild only when the declarations below change; the script loads the .dll as-is and never
# runs the C# compiler at startup (that is where ~30 MB of its memory went).
$ErrorActionPreference = 'Stop'

$source = @'
using System;
using System.Runtime.InteropServices;

namespace PowerSelector
{
    public static class Native
    {
        [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
        [DllImport("user32.dll")] public static extern bool DestroyIcon(IntPtr hIcon);
        [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
        [DllImport("user32.dll")] public static extern int GetWindowLong(IntPtr hWnd, int index);
        [DllImport("user32.dll")] public static extern int SetWindowLong(IntPtr hWnd, int index, int value);
        [DllImport("user32.dll")] public static extern short GetAsyncKeyState(int vKey);

        [DllImport("psapi.dll")] public static extern bool EmptyWorkingSet(IntPtr hProcess);
        [DllImport("kernel32.dll")] public static extern IntPtr GetConsoleWindow();
        [DllImport("kernel32.dll")] public static extern IntPtr GetCurrentProcess();
    }
}
'@

$out = Join-Path $PSScriptRoot 'PowerSelector.Native.dll'
if (Test-Path -LiteralPath $out) { Remove-Item -LiteralPath $out -Force }

Add-Type -TypeDefinition $source -OutputAssembly $out -OutputType Library

"built: $out ({0:N0} bytes)" -f (Get-Item -LiteralPath $out).Length

# Load it the way the script does, then prove the type is usable.
Add-Type -Path $out
$type = [PowerSelector.Native]
"type: $($type.FullName)"
"methods: " + (($type.GetMethods() | Where-Object { $_.IsStatic } | ForEach-Object Name | Sort-Object) -join ', ')
"current process handle: " + $type::GetCurrentProcess()
