# Installs (or removes, with -Remove) the GamePad's virtual screen. Needs administrator.
param([Alias('Quitar')][switch]$Remove)
$dir = Split-Path -Parent $MyInvocation.MyCommand.Path
Start-Transcript "$dir\instalar.log" -Force | Out-Null
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices; using System.Text;
public static class Device {
    [StructLayout(LayoutKind.Sequential)] struct Info { public int size; public Guid type; public int inst; public IntPtr reserved; }
    [DllImport("setupapi.dll", SetLastError=true)] static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid type, IntPtr parent);
    [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)] static extern bool SetupDiCreateDeviceInfoW(IntPtr set, string name, ref Guid type, string text, IntPtr parent, int flags, ref Info info);
    [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)] static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref Info info, int property, byte[] data, int size);
    [DllImport("setupapi.dll", SetLastError=true)] static extern bool SetupDiCallClassInstaller(int function, IntPtr set, ref Info info);
    [DllImport("newdev.dll", SetLastError=true, CharSet=CharSet.Unicode)] static extern bool UpdateDriverForPlugAndPlayDevicesW(IntPtr parent, string id, string inf, int flags, out bool reboot);
    static void Check(bool ok, string what) { if (!ok) throw new Exception(what + ": error 0x" + Marshal.GetLastWin32Error().ToString("X")); }
    public static void Create(string id) {
        Guid display = new Guid("4D36E968-E325-11CE-BFC1-08002BE10318");
        IntPtr set = SetupDiCreateDeviceInfoList(ref display, IntPtr.Zero);
        Info info = new Info(); info.size = Marshal.SizeOf(typeof(Info));
        Check(SetupDiCreateDeviceInfoW(set, "Display", ref display, null, IntPtr.Zero, 1, ref info), "create");
        byte[] ids = Encoding.Unicode.GetBytes(id + "\0\0");
        Check(SetupDiSetDeviceRegistryPropertyW(set, ref info, 1, ids, ids.Length), "identify");
        Check(SetupDiCallClassInstaller(0x19, set, ref info), "register");
    }
    public static bool Install(string id, string inf) { bool reboot; Check(UpdateDriverForPlugAndPlayDevicesW(IntPtr.Zero, id, inf, 1, out reboot), "install"); return reboot; }
}
'@
function Get-Screen { Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains 'Root\MttVDD' } }
try {
    if ($Remove) {
        Get-Screen | ForEach-Object { pnputil /remove-device $_.InstanceId }
        $inf = Get-ChildItem "$env:windir\INF\oem*.inf" | Where-Object { Select-String -Path $_ -Pattern 'Root\\MttVDD' -Quiet }
        $inf | ForEach-Object { pnputil /delete-driver $_.Name /uninstall }
        "REMOVED"
    } else {
        New-Item -ItemType Directory -Force C:\VirtualDisplayDriver | Out-Null
        Copy-Item "$dir\vdd_settings.xml" C:\VirtualDisplayDriver\vdd_settings.xml -Force
        $new = -not (Get-Screen)
        if ($new) { [Device]::Create('Root\MttVDD') }
        try { "reboot: $([Device]::Install('Root\MttVDD', "$dir\driver\MttVDD.inf"))" }
        catch { if ($new) { Get-Screen | ForEach-Object { pnputil /remove-device $_.InstanceId } }; throw }
        "INSTALLED"
    }
} catch { "FAILED: $_" }
Get-Screen | Format-List FriendlyName, Status, InstanceId
Stop-Transcript | Out-Null
