// Padghost installer: copies the app and sets up whatever is missing (Barista, usbipd-win, virtualization and extras).
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Compression;
using System.IO.Pipes;
using System.Net;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Cryptography;
using System.Security.Principal;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

[assembly: AssemblyTitle("Padghost Setup")]
[assembly: AssemblyProduct("Padghost")]
[assembly: AssemblyVersion("0.2.0.0")]

class Failure : Exception { public Failure(string text) : base(text) { } }

static class Steps
{
    const string UninstallKey = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\Padghost";
    static readonly string ProgramFolder = Environment.GetEnvironmentVariable("ProgramW6432") ?? Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
    public static string Barista = Path.Combine(ProgramFolder, @"Barista\runtime");
    static readonly string Usbipd = Path.Combine(ProgramFolder, @"usbipd-win\usbipd.exe");
    static readonly string SystemFolder = Environment.GetFolderPath(Environment.SpecialFolder.System);
    static readonly string PowerShell = Path.Combine(SystemFolder, @"WindowsPowerShell\v1.0\powershell.exe");
    public static string Target = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), @"Programs\Padghost");
    public static Action<string> Notify = delegate { };
    public static bool NeedsReboot, Testing;

    [DllImport("WinHvPlatform.dll")] static extern int WHvGetCapability(int code, out int value, int size, out int written);

    public static bool HasApp() { return File.Exists(Path.Combine(Target, "Padghost.exe")); }
    public static bool HasBarista() { return File.Exists(Path.Combine(Barista, @"provision\recipe.json")); }
    // Barista doesn't include its Linux when installed: it's prepared afterwards, and it's these two disks.
    public static bool HasLinux()
    {
        string recipe = Path.Combine(Barista, @"provision\recipe.json");
        if (!File.Exists(recipe)) return false;
        string text = File.ReadAllText(recipe);
        var guest = Regex.Match(text, "\"backendId\"\\s*:\\s*\"([0-9a-f]{64})\"");
        var system = Regex.Match(text, "\"environmentId\"\\s*:\\s*\"([0-9a-f]{64})\"");
        return guest.Success && File.Exists(Path.Combine(Barista, "guest-" + guest.Groups[1].Value + ".qcow2")) &&
            (!system.Success || File.Exists(Path.Combine(Barista, "environment-" + system.Groups[1].Value + ".qcow2")));
    }
    public static bool HasConnection() { return HasBarista() && HasUsbipd() && HasLinux(); }
    public static bool HasUsbipd() { return File.Exists(Usbipd); }
    public static bool HasVirtualization()
    {
        try { int value, n; return WHvGetCapability(0, out value, 4, out n) == 0 && value != 0; }
        catch (DllNotFoundException) { return false; }
        catch (EntryPointNotFoundException) { return false; }
    }
    public static bool HasController()
    {
        using (var k = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Services\ViGEmBus")) return k != null;
    }
    public static bool HasScreen()
    {
        using (var k = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\ROOT\DISPLAY"))
            if (k != null)
                foreach (string name in k.GetSubKeyNames())
                    using (var d = k.OpenSubKey(name))
                    {
                        var ids = d == null ? null : d.GetValue("HardwareID") as string[];
                        if (ids != null && Array.Exists(ids, delegate(string s) { return string.Equals(s, @"Root\MttVDD", StringComparison.OrdinalIgnoreCase); })) return true;
                    }
        return false;
    }

    public static string FileHash(string file)
    {
        using (var sha = SHA256.Create())
        using (var f = File.OpenRead(file)) return BitConverter.ToString(sha.ComputeHash(f)).Replace("-", "").ToLowerInvariant();
    }
    public static bool IsAdmin() { return new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator); }
    // With administrator permission, only administrators can change the folder: that way
    // nobody can swap a file between checking it and running it.
    static string TempFolder()
    {
        string dir = Path.Combine(Path.GetTempPath(), "Padghost-" + Guid.NewGuid().ToString("N"));
        if (!IsAdmin()) { Directory.CreateDirectory(dir); return dir; }
        var acl = new DirectorySecurity();
        acl.SetAccessRuleProtection(true, false);
        foreach (var who in new[] { WellKnownSidType.BuiltinAdministratorsSid, WellKnownSidType.LocalSystemSid })
            acl.AddAccessRule(new FileSystemAccessRule(new SecurityIdentifier(who, null), FileSystemRights.FullControl,
                InheritanceFlags.ContainerInherit | InheritanceFlags.ObjectInherit, PropagationFlags.None, AccessControlType.Allow));
        acl.SetOwner(new SecurityIdentifier(WellKnownSidType.BuiltinAdministratorsSid, null));
        Directory.CreateDirectory(dir, acl);
        return dir;
    }
    // Downloads and checks: if the file is not exactly the expected one, it isn't used.
    public static string Download(string url, string name, string hash)
    {
        string dir = TempFolder(), file = Path.Combine(dir, name);
        try
        {
            var request = (HttpWebRequest)WebRequest.Create(url);
            request.UserAgent = "Padghost-Setup";
            request.Timeout = request.ReadWriteTimeout = 30000;
            using (var answer = request.GetResponse())
            using (var from = answer.GetResponseStream())
            using (var to = File.Create(file))
            {
                var b = new byte[1 << 16];
                long done = 0, total = answer.ContentLength;
                int n, last = -1;
                while ((n = from.Read(b, 0, b.Length)) > 0)
                {
                    to.Write(b, 0, n);
                    done += n;
                    int part = total > 0 ? (int)(done * 100 / total) : 0;
                    if (part != last) { last = part; Notify(T.X("Downloading ", "Descargando ") + name + "... " + part + " %"); }
                }
                if (total > 0 && done != total) throw new Failure(T.X("The download of " + name + " was cut off. Try again.", "La descarga de " + name + " se ha cortado. Prueba otra vez."));
            }
        }
        catch (WebException e) { DeleteFolder(dir); throw new Failure(T.X("Could not download ", "No se ha podido descargar ") + name + ": " + e.Message); }
        catch (IOException e) { DeleteFolder(dir); throw new Failure(T.X("Could not download ", "No se ha podido descargar ") + name + ": " + e.Message); }
        if (FileHash(file) != hash) { DeleteFolder(dir); throw new Failure(name + T.X(" is not the expected file. It was not installed.", " no es el archivo esperado. No se ha instalado.")); }
        return file;
    }
    public static void DeleteFolder(string temp)
    {
        try { Directory.Delete(temp, true); } catch (IOException) { } catch (UnauthorizedAccessException) { }
    }
    // No windows. "line" receives what the program writes.
    static int Run(string exe, string args, Action<string> line)
    {
        var info = new ProcessStartInfo(exe, args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true, WorkingDirectory = SystemFolder };
        using (var p = new Process { StartInfo = info })
        {
            p.OutputDataReceived += delegate(object o, DataReceivedEventArgs e) { if (e.Data != null) line(e.Data); };
            p.ErrorDataReceived += delegate(object o, DataReceivedEventArgs e) { if (e.Data != null) line(e.Data); };
            p.Start();
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
            p.WaitForExit();
            return p.ExitCode;
        }
    }
    static int Script(string file, string args, Action<string> line)
    {
        return Run(PowerShell, "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + file + "\" " + args, line);
    }

    static bool AppIsOpen()
    {
        try { using (EventWaitHandle.OpenExisting("Padghost.Salir")) return true; } catch (WaitHandleCannotBeOpenedException) { return false; }
    }
    static void CloseApp()
    {
        if (Testing || !AppIsOpen()) return;
        Notify(T.X("Closing Padghost...", "Cerrando Padghost..."));
        using (var e = EventWaitHandle.OpenExisting("Padghost.Salir")) e.Set();
        for (int i = 0; i < 180 && AppIsOpen(); ++i) Thread.Sleep(500);
        if (AppIsOpen()) throw new Failure(T.X("Close Padghost and try again.", "Cierra Padghost y prueba otra vez."));
        Thread.Sleep(500);
    }
    static List<string> PackedFiles()
    {
        var list = new List<string>();
        using (var zip = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip")))
            foreach (var e in zip.Entries) if (e.Name != "") list.Add(e.FullName.Replace('/', '\\'));
        return list;
    }
    public static void CopyApp()
    {
        CloseApp();
        Notify(T.X("Copying the app...", "Copiando la app..."));
        using (var zip = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip")))
            foreach (var e in zip.Entries)
            {
                if (e.Name == "") continue;
                string file = Path.Combine(Target, e.FullName.Replace('/', '\\'));
                Directory.CreateDirectory(Path.GetDirectoryName(file));
                e.ExtractToFile(file, true);
            }
    }
    public static void Register(bool desktop)
    {
        T.Save(Path.Combine(Target, "datos"));
        string exe = Path.Combine(Target, "Padghost.exe"), remove = Path.Combine(Target, "Desinstalar.exe"), me = Application.ExecutablePath;
        if (!string.Equals(me, remove, StringComparison.OrdinalIgnoreCase)) File.Copy(me, remove, true);
        Shortcut(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), "Padghost.lnk"), exe);
        if (desktop) Shortcut(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), "Padghost.lnk"), exe);
        using (var k = Registry.CurrentUser.CreateSubKey(UninstallKey))
        {
            k.SetValue("DisplayName", "Padghost");
            k.SetValue("DisplayVersion", "0.2.0");
            k.SetValue("DisplayIcon", exe);
            k.SetValue("InstallLocation", Target);
            k.SetValue("UninstallString", "\"" + remove + "\" --uninstall");
            k.SetValue("NoModify", 1);
            k.SetValue("NoRepair", 1);
        }
    }
    static void Shortcut(string link, string exe)
    {
        object shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell"));
        object s = shell.GetType().InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, shell, new object[] { link });
        s.GetType().InvokeMember("TargetPath", BindingFlags.SetProperty, null, s, new object[] { exe });
        s.GetType().InvokeMember("WorkingDirectory", BindingFlags.SetProperty, null, s, new object[] { Path.GetDirectoryName(exe) });
        s.GetType().InvokeMember("Save", BindingFlags.InvokeMethod, null, s, null);
    }

    // Everything Barista needs, without opening any of its windows. "cancel" is a file: if it appears, we stop.
    public static void InstallConnection(string cancel)
    {
        string last = "";
        Action<string> keep = delegate(string t) { if (t.Trim() != "") last = t.Trim(); };
        if (!HasBarista())
        {   // the version everything was tested with; --install-only is its windowless mode
            string file = Download("https://github.com/ProjectBarista/Barista/releases/download/build-0.2.110/BaristaSetup.exe", "BaristaSetup.exe",
                "1a303926b08b2beaeaf9dfba6bfcee6740697ab2721e9ba44f7eceaaa9d47646");
            Notify(T.X("Installing Barista...", "Instalando Barista..."));
            int code;
            try { code = Run(file, "--install-only", keep); } finally { DeleteFolder(Path.GetDirectoryName(file)); }
            if (code == 3010) NeedsReboot = true;
            if (!HasBarista()) throw new Failure(T.X("Barista could not be installed (code ", "Barista no se ha podido instalar (código ") + code + "). " + last);
        }
        if (!HasUsbipd())
        {   // Barista already includes the original usbipd-win installer and checks its signature
            Notify(T.X("Installing usbipd-win...", "Instalando usbipd-win..."));
            int code = Script(Path.Combine(Barista, @"usb\setup-usb.ps1"), "", keep);
            if (code == 3010) NeedsReboot = true;
            else if (code != 0) throw new Failure(T.X("usbipd-win could not be installed. ", "usbipd-win no se ha podido instalar. ") + last);
        }
        if (!HasLinux() && HasVirtualization()) PrepareLinux(cancel); // no virtualization, after a reboot
    }
    // Sometimes Linux freezes while booting and Barista would wait an hour and a half: we watch it and try again.
    // The finished download is reused.
    public static void PrepareLinux(string cancel)
    {
        string dir = TempFolder();
        try
        {
            for (int turn = 1; ; ++turn)
            {
                string last = "", stop = Path.Combine(dir, "stop-" + turn);
                foreach (string log in LogFiles) File.Delete(Path.Combine(Barista, "provision", log));
                Notify(T.X("Preparing Linux...", "Preparando Linux..."));
                bool blocked = false;
                using (var done = new ManualResetEvent(false))
                {
                    var watch = new Thread(delegate()
                    {
                        while (!done.WaitOne(100))
                        {
                            PreciseClock();
                            blocked = IsFrozen();
                            if (blocked || File.Exists(cancel)) { File.WriteAllText(stop, ""); return; }
                        }
                    }) { IsBackground = true };
                    watch.Start();
                    int code;
                    try
                    {
                        code = Script(Path.Combine(Barista, @"provision\provision-guest.ps1"), "-CancelFile \"" + stop + "\"", delegate(string t)
                        {
                            string progress = Progress(t);
                            if (progress != null) Notify(progress); else if (t.Trim() != "") last = t.Trim();
                        });
                    }
                    finally { done.Set(); watch.Join(); }
                    if (File.Exists(cancel)) throw new Failure(T.X("Cancelled. Press the button to continue where it stopped.", "Has cancelado la preparación. Pulsa el botón para seguir donde se quedó."));
                    if (code == 0 && HasLinux()) return;
                }
                if (!blocked)
                    throw new Failure(last.Contains("7 GiB") ? T.X("7 GB of free disk space are needed to prepare Linux.", "Hacen falta 7 GB libres en el disco para preparar Linux.") : T.X("Linux could not be prepared. ", "No se ha podido preparar Linux. ") + last);
                if (turn == 8) throw new Failure(T.X("Linux keeps freezing at startup. Restart your PC and try again: the download is kept.", "Linux se bloquea al arrancar. Reinicia el PC y prueba otra vez: la descarga se conserva."));
                Notify(T.X("Linux froze at startup. Retrying (" + (turn + 1) + " of 8)...", "Linux se ha bloqueado al arrancar. Repitiendo (" + (turn + 1) + " de 8)..."));
            }
        }
        finally { DeleteFolder(dir); }
    }
    static readonly string[] LogFiles = { "prepare-console.log", "update-console.log", "check-console.log" };
    static bool IsFrozen()
    {
        foreach (string log in LogFiles)
            try
            {
                using (var f = new FileStream(Path.Combine(Barista, "provision", log), FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
                {   // the tail is enough: nothing else is written after the freeze
                    f.Position = Math.Max(0, f.Length - 16384);
                    if (new StreamReader(f, Encoding.ASCII).ReadToEnd().Contains("Kernel panic")) return true;
                }
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        return false;
    }
    // Windows 11 gives an imprecise clock to programs without a window, and Linux checks it while booting.
    [StructLayout(LayoutKind.Sequential)] struct PowerThrottling { public uint Version, Control, State; }
    [DllImport("kernel32.dll")] static extern bool SetProcessInformation(IntPtr process, int kind, ref PowerThrottling info, int size);
    static readonly List<int> Adjusted = new List<int>();
    static void PreciseClock()
    {
        foreach (var p in Process.GetProcessesByName("qemu-system-x86_64"))
            using (p)
                try
                {
                    if (Adjusted.Contains(p.Id) || !p.MainModule.FileName.StartsWith(Barista, StringComparison.OrdinalIgnoreCase)) continue;
                    var info = new PowerThrottling { Version = 1, Control = 5, State = 0 };
                    SetProcessInformation(p.Handle, 4, ref info, Marshal.SizeOf(typeof(PowerThrottling)));
                    Adjusted.Add(p.Id);
                }
                catch (System.ComponentModel.Win32Exception) { }
                catch (InvalidOperationException) { }
    }
    // Translates Barista's messages: BARISTA_PROGRESS {"stage":1,"message":"...","value":1,"maximum":2}
    public static string Progress(string line)
    {
        if (!line.StartsWith("BARISTA_PROGRESS ")) return null;
        var stage = Regex.Match(line, "\"stage\":(\\d)");
        var value = Regex.Match(line, "\"value\":(\\d+)");
        var maximum = Regex.Match(line, "\"maximum\":(\\d+)");
        string text = line.Contains("Downloading Ubuntu") ? T.X("Downloading Linux", "Descargando Linux") : line.Contains("Downloading Linux package") ? T.X("Downloading Linux packages", "Descargando paquetes de Linux") :
            line.Contains("Unpacking") || line.Contains("Configuring") ? T.X("Installing Linux packages", "Instalando paquetes de Linux") : line.Contains("Saving the Linux disk") ? T.X("Saving Linux", "Guardando Linux") :
            line.Contains("is ready") ? T.X("Linux is ready", "Linux está listo") : T.X("Preparing Linux", "Preparando Linux");
        string part = stage.Success ? T.X(" (part " + stage.Groups[1].Value + " of 3)", " (parte " + stage.Groups[1].Value + " de 3)") : "";
        long total;
        if (value.Success && maximum.Success && (total = long.Parse(maximum.Groups[1].Value)) > 0) part += ": " + long.Parse(value.Groups[1].Value) * 100 / total + " %";
        return text + part;
    }
    public static void EnableVirtualization()
    {
        Notify(T.X("Turning on Windows virtualization...", "Activando la virtualización de Windows..."));
        int code = Run(Path.Combine(SystemFolder, "dism.exe"), "/online /enable-feature /featurename:HypervisorPlatform /all /norestart /quiet", delegate { });
        if (code != 0 && code != 3010) throw new Failure(T.X("Virtualization could not be turned on (code ", "No se ha podido activar la virtualización (código ") + code + ").");
        if (!HasVirtualization()) NeedsReboot = true;
    }
    public static void InstallController()
    {
        string file = Download("https://github.com/nefarius/ViGEmBus/releases/download/v1.22.0/ViGEmBus_1.22.0_x64_x86_arm64.exe", "ViGEmBus.exe",
            "89220a7865076b342892f98865f3499fb7c4cfd673159e89d352c360fd014c6a");
        Notify(T.X("Installing the Xbox controller...", "Instalando el mando de Xbox..."));
        int code;
        try { code = Run(file, "/exenoui /qn /norestart", delegate { }); } finally { DeleteFolder(Path.GetDirectoryName(file)); }
        if (code == 3010) NeedsReboot = true;
        if (!HasController()) throw new Failure(T.X("The Xbox controller was not installed (code " + code + "). It's optional: you can continue without it.", "El mando de Xbox no se ha instalado (código " + code + "). Es opcional: puedes seguir sin él."));
    }
    public static void InstallScreen()
    {
        string zip = Download("https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip", "VirtualDisplay.zip",
            "9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066");
        string dir = Path.GetDirectoryName(zip);
        try
        {
            PlaceDriver(zip, dir);
            using (var app = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip")))
                foreach (string f in new[] { "instalar.ps1", "vdd_settings.xml" }) app.GetEntry("pantalla/" + f).ExtractToFile(Path.Combine(dir, f));
            Notify(T.X("Installing the GamePad screen...", "Instalando la pantalla del GamePad..."));
            Script(Path.Combine(dir, "instalar.ps1"), "", delegate { });
        }
        finally { DeleteFolder(dir); }
        if (!HasScreen()) throw new Failure(T.X("The GamePad's own screen was not installed. It's optional: you can continue without it.", "La pantalla propia no se ha instalado. Es opcional: puedes seguir sin ella."));
    }
    public static void PlaceDriver(string file, string where)
    {
        string dir = Path.Combine(where, "driver");
        Directory.CreateDirectory(dir);
        using (var zip = ZipFile.OpenRead(file))
            foreach (var e in zip.Entries)
                if (e.Name.StartsWith("MttVDD.", StringComparison.OrdinalIgnoreCase)) e.ExtractToFile(Path.Combine(dir, e.Name), true);
        foreach (string f in new[] { "MttVDD.inf", "MttVDD.dll", "MttVDD.cat" })
            if (!File.Exists(Path.Combine(dir, f))) throw new Failure(f + T.X(" is missing from the virtual screen download.", " falta en la descarga de la pantalla virtual."));
    }

    // With the CPU at 100 % (very heavy games), usbipd gets no turn and the GamePad drops.
    // Windows gives it high priority every time it starts. "OwnKey" remembers that we set it.
    const string PriorityKey = @"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options\usbipd.exe\PerfOptions", OwnKey = @"SOFTWARE\Padghost";
    public static bool HasPriority()
    {
        using (var k = Registry.LocalMachine.OpenSubKey(PriorityKey)) return k != null && k.GetValue("CpuPriorityClass") is int && (int)k.GetValue("CpuPriorityClass") == 3;
    }
    public static bool IsOurs() { using (var k = Registry.LocalMachine.OpenSubKey(OwnKey)) return k != null && k.GetValue("PrioridadUsb") != null; }
    public static void SetPriority()
    {
        Notify(T.X("Giving priority to the USB adapter...", "Dando prioridad al adaptador USB..."));
        if (!HasPriority())
        {
            using (var k = Registry.LocalMachine.CreateSubKey(PriorityKey)) k.SetValue("CpuPriorityClass", 3, RegistryValueKind.DWord);
            using (var k = Registry.LocalMachine.CreateSubKey(OwnKey)) k.SetValue("PrioridadUsb", 1, RegistryValueKind.DWord);
        }
        // The one already running won't notice until a reboot: change it now.
        try { Process.EnterDebugMode(); } catch (System.ComponentModel.Win32Exception) { }
        foreach (var p in Process.GetProcessesByName("usbipd"))
            using (p) try { p.PriorityClass = ProcessPriorityClass.High; } catch (System.ComponentModel.Win32Exception) { NeedsReboot = true; } catch (InvalidOperationException) { }
    }
    static void RemovePriority()
    {
        if (!IsOurs()) return;
        using (var k = Registry.LocalMachine.OpenSubKey(PriorityKey, true)) if (k != null) k.DeleteValue("CpuPriorityClass", false);
        string parent = Path.GetDirectoryName(PriorityKey);
        foreach (string key in new[] { PriorityKey, parent }) // only if they end up empty
        {
            bool empty;
            using (var k = Registry.LocalMachine.OpenSubKey(key)) empty = k != null && k.ValueCount == 0 && k.SubKeyCount == 0;
            if (empty) Registry.LocalMachine.DeleteSubKey(key, false);
        }
        Registry.LocalMachine.DeleteSubKeyTree(OwnKey, false);
    }

    // The webcam is loaded by a Windows service: it goes in Program Files, where only an administrator can write,
    // and it comes from this installer, not from the app folder.
    const string ClassKey = @"SOFTWARE\Classes\CLSID\{6B0D1E52-7C1B-4E0C-9A35-50AD6057CA3E}";
    static readonly string CameraDll = Path.Combine(ProgramFolder, @"Padghost\PadghostCamara.dll");
    static bool HasCamera() { using (var k = Registry.LocalMachine.OpenSubKey(ClassKey + @"\InprocServer32")) return k != null && string.Equals(k.GetValue(null) as string, CameraDll, StringComparison.OrdinalIgnoreCase); }
    public static bool HasWebcam()
    {
        if (!HasCamera() || !File.Exists(CameraDll)) return false;
        using (var zip = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip")))
        using (var a = zip.GetEntry("motor/PadghostCamara.dll").Open())
        using (var sha = System.Security.Cryptography.SHA256.Create())
            return BitConverter.ToString(sha.ComputeHash(a)).Replace("-", "").ToLowerInvariant() == FileHash(CameraDll);
    }
    public static void InstallWebcam()
    {
        Notify(T.X("Installing the webcam...", "Instalando la webcam..."));
        Directory.CreateDirectory(Path.GetDirectoryName(CameraDll));
        if (File.Exists(CameraDll)) SetAside();
        using (var zip = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip"))) zip.GetEntry("motor/PadghostCamara.dll").ExtractToFile(CameraDll, true);
        using (var k = Registry.LocalMachine.CreateSubKey(ClassKey)) k.SetValue(null, "Padghost");
        using (var k = Registry.LocalMachine.CreateSubKey(ClassKey + @"\InprocServer32")) { k.SetValue(null, CameraDll); k.SetValue("ThreadingModel", "Both"); }
        if (!HasWebcam()) throw new Failure(T.X("The webcam was not installed. It's optional: you can continue without it.", "La webcam no se ha instalado. Es opcional: puedes seguir sin ella."));
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool MoveFileEx(string from, string to, int flags);
    // If Windows is using it, it can't be deleted but it can be renamed; it's deleted on reboot.
    static void SetAside()
    {
        try { File.Delete(CameraDll); return; } catch (IOException) { } catch (UnauthorizedAccessException) { }
        string old = CameraDll + "." + Guid.NewGuid().ToString("N") + ".old";
        File.Move(CameraDll, old);
        MoveFileEx(old, null, 4);
    }
    static void RemoveWebcam()
    {
        if (!HasCamera()) return;
        Registry.LocalMachine.DeleteSubKeyTree(ClassKey, false);
        if (File.Exists(CameraDll)) SetAside();
        try { Directory.Delete(Path.GetDirectoryName(CameraDll)); } catch (IOException) { MoveFileEx(Path.GetDirectoryName(CameraDll), null, 4); }
    }
    public static bool HasSystemParts() { return HasCamera() || IsOurs(); }
    public static void RemoveSystemParts() { RemoveWebcam(); RemovePriority(); }

    // After the reboot, Windows opens the installer once to continue.
    public static void ContinueAfterReboot()
    {
        using (var k = Registry.CurrentUser.CreateSubKey(@"Software\Microsoft\Windows\CurrentVersion\RunOnce"))
            k.SetValue("Padghost", "\"" + Path.Combine(Target, "Desinstalar.exe") + "\" --continue");
    }

    // Removes only what the installer put there. Never deletes a whole folder with other people's things.
    public static void Remove(bool data)
    {
        CloseApp();
        foreach (string f in PackedFiles()) DeleteOne(Path.Combine(Target, f));
        foreach (string f in new[] { @"motor\principal.txt", @"motor\resolucion.txt", @"pantalla\instalar.log", @"pantalla\driver\MttVDD.inf", @"pantalla\driver\MttVDD.dll", @"pantalla\driver\MttVDD.cat" })
            DeleteOne(Path.Combine(Target, f));
        if (data) DeleteFolder(Path.Combine(Target, "datos"));
        foreach (string d in new[] { @"pantalla\driver", "pantalla", "motor" })
            try { Directory.Delete(Path.Combine(Target, d)); } catch (IOException) { }
    }
    static void DeleteOne(string file) { try { File.Delete(file); } catch (IOException) { } catch (UnauthorizedAccessException) { } }
    public static void Unregister()
    {
        DeleteOne(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), "Padghost.lnk"));
        DeleteOne(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), "Padghost.lnk"));
        Registry.CurrentUser.DeleteSubKeyTree(UninstallKey, false);
        // This very file is deleted when it closes; the folder, only if it ends up empty.
        string me = Path.Combine(Target, "Desinstalar.exe");
        Process.Start(new ProcessStartInfo(Path.Combine(SystemFolder, "cmd.exe"), "/c ping -n 3 127.0.0.1 >nul & del \"" + me + "\" & rmdir \"" + Target + "\"") { UseShellExecute = false, CreateNoWindow = true });
    }
}

// The part that needs an administrator: this same program, opened just once with permission.
// Reports what it's doing through a pipe, in "kind|step|text" lines.
static class Helper
{
    public static int Work(string pipe, string steps, string cancel)
    {
        using (var client = new NamedPipeClientStream(".", pipe, PipeDirection.Out))
        {
            client.Connect(20000);
            var w = new StreamWriter(client, new UTF8Encoding(false)) { AutoFlush = true };
            string current = "";
            Action<string, string> say = delegate(string kind, string text)
            {
                lock (w) try { w.WriteLine(kind + "|" + current + "|" + text.Replace("\r", " ").Replace("\n", " ")); } catch (IOException) { }
            };
            Steps.Notify = delegate(string t) { say("TEXT", t); };
            SetThreadExecutionState(0x80000001); // keep the PC from sleeping halfway
            foreach (string step in steps.Split(','))
            {
                if (step == "es") { T.Spanish = true; continue; }
                current = step;
                say("START", "");
                try
                {
                    if (step == "virtual") Steps.EnableVirtualization();
                    if (step == "connection") Steps.InstallConnection(cancel);
                    if (step == "usb") Steps.SetPriority();
                    if (step == "webcam") Steps.InstallWebcam();
                    if (step == "remove") Steps.RemoveSystemParts();
                    if (step == "controller") Steps.InstallController();
                    if (step == "pantalla") Steps.InstallScreen();
                    if (step == "linux") Steps.PrepareLinux(cancel); // tests only
                    say("DONE", "");
                }
                catch (Failure e) { say("FAILED", e.Message); if (step == "virtual" || step == "connection") break; }
                catch (Exception e) { say("FAILED", T.X("Something went wrong: ", "Algo ha fallado: ") + e.Message); if (step == "virtual" || step == "connection") break; }
            }
            say("END", Steps.NeedsReboot ? "reboot" : "");
        }
        return 0;
    }
    [DllImport("kernel32.dll")] static extern uint SetThreadExecutionState(uint flags);

    // Opens it and passes on every line. Returns false if it closes without finishing.
    public static bool Request(string steps, string cancel, string extra, bool admin, Action<string, string, string> line)
    {
        string name = "Padghost-" + Guid.NewGuid().ToString("N");
        using (var server = new NamedPipeServerStream(name, PipeDirection.In, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous))
        {
            Process p;
            try { p = Process.Start(new ProcessStartInfo(Application.ExecutablePath, "--admin " + name + " " + steps + " \"" + cancel + "\"" + extra) { UseShellExecute = true, Verb = admin ? "runas" : "" }); }
            catch (System.ComponentModel.Win32Exception) { throw new Failure(T.X("Administrator permission is needed to install. Press the button to try again.", "Hace falta tu permiso de administrador para instalar. Pulsa el botón para probar otra vez.")); }
            using (p)
            {
                var wait = server.BeginWaitForConnection(null, null);
                while (!wait.AsyncWaitHandle.WaitOne(500)) if (p.HasExited) return false;
                server.EndWaitForConnection(wait);
                bool end = false;
                using (var r = new StreamReader(server, Encoding.UTF8))
                {
                    string t;
                    while ((t = r.ReadLine()) != null)
                    {
                        string[] part = t.Split(new[] { '|' }, 3);
                        if (part.Length != 3) continue;
                        end |= part[0] == "END";
                        line(part[0], part[1], part[2]);
                    }
                }
                return end;
            }
        }
    }
}

class Step
{
    public string Id, Name, Note;
    public bool Optional;
    public Func<bool> IsDone;
    public CheckBox Box;
    public Label State;
}

class MainWindow : Form
{
    static readonly Color Background = Color.FromArgb(20, 24, 32), TextColor = Color.White, Soft = Color.FromArgb(178, 187, 204),
        Blue = Color.FromArgb(0, 120, 215), Green = Color.FromArgb(70, 200, 120), Red = Color.FromArgb(255, 120, 110);
    readonly List<Step> m_steps = new List<Step>();
    readonly Label m_status = new Label();
    readonly Button m_go = new Button();
    readonly CheckBox m_desktop = new CheckBox();
    readonly LinkLabel m_language = new LinkLabel();
    readonly string m_cancel = Path.Combine(Path.GetTempPath(), "Padghost-cancel-" + Guid.NewGuid().ToString("N"));
    readonly bool m_resumed;
    bool m_busy, m_done, m_copied, m_restart;

    public MainWindow(bool resumed)
    {
        m_resumed = resumed;
        Text = T.X("Install Padghost", "Instalar Padghost");
        SuspendLayout();
        AutoScaleDimensions = new SizeF(96, 96);
        AutoScaleMode = AutoScaleMode.Dpi;
        ClientSize = new Size(560, 540);
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        BackColor = Background;
        ForeColor = TextColor;
        Font = new Font("Segoe UI", 10);
        Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);
        AddLabel("Padghost", 24, 16, 400, 36, new Font("Segoe UI Semibold", 17), TextColor);
        AddLabel(T.X("Use your Wii U GamePad with your PC. Checked items will be installed.", "Usa el GamePad de Wii U con tu PC. Se instalará lo que esté marcado."), 24, 52, 512, 24, Font, Soft);

        m_steps.Add(new Step { Id = "app", Name = "Padghost", Note = T.X("The app.", "La app."), IsDone = delegate { return m_copied; } });
        m_steps.Add(new Step { Id = "virtual", Name = T.X("Windows virtualization", "Virtualización de Windows"), Note = T.X("Already part of Windows, it just gets turned on. Needs a restart.", "Ya viene con Windows, solo se activa. Pide reiniciar."), IsDone = Steps.HasVirtualization });
        m_steps.Add(new Step { Id = "connection", Name = T.X("GamePad connection (Barista)", "Conexión con el mando (Barista)"), Note = T.X("Downloads about 1 GB. The longest step: about 15 minutes.", "Descarga cerca de 1 GB. Es lo que más tarda: unos 15 minutos."), IsDone = Steps.HasConnection });
        m_steps.Add(new Step { Id = "usb", Name = T.X("USB priority", "Prioridad del USB"), Note = T.X("So heavy games don't cut the GamePad off.", "Para que los juegos pesados no corten el mando."), IsDone = Steps.HasPriority });
        m_steps.Add(new Step { Id = "controller", Name = T.X("Xbox controller (ViGEmBus)", "Mando de Xbox (ViGEmBus)"), Note = T.X("Optional. To play games with the GamePad buttons.", "Opcional. Para jugar con los botones del GamePad."), Optional = true, IsDone = Steps.HasController });
        m_steps.Add(new Step { Id = "pantalla", Name = T.X("Own screen (Virtual Display Driver)", "Pantalla propia (Virtual Display Driver)"), Note = T.X("Optional. The GamePad becomes an extra monitor, not a copy.", "Opcional. El GamePad es un monitor más, no una copia."), Optional = true, IsDone = Steps.HasScreen });
        m_steps.Add(new Step { Id = "webcam", Name = T.X("Webcam", "Webcam"), Note = T.X("Optional. Use the GamePad camera in Discord, OBS and others.", "Opcional. Usa la cámara del mando en Discord, OBS y otros."), Optional = true, IsDone = Steps.HasWebcam });
        int y = 92;
        foreach (var s in m_steps)
        {
            s.Box = new CheckBox { Text = s.Name, Font = new Font("Segoe UI Semibold", 10), ForeColor = TextColor, AutoCheck = s.Optional };
            s.Box.SetBounds(26, y, 390, 24);
            Controls.Add(s.Box);
            AddLabel(s.Note, 44, y + 23, 400, 22, new Font("Segoe UI", 9), Soft);
            s.State = AddLabel("", 420, y, 116, 24, Font, Soft);
            s.State.TextAlign = ContentAlignment.MiddleRight;
            y += 48;
        }
        m_desktop.SetBounds(26, 432, 400, 24);
        m_desktop.Text = T.X("Create a desktop shortcut", "Crear un acceso directo en el escritorio");
        m_desktop.Checked = true;
        m_desktop.ForeColor = Soft;
        Controls.Add(m_desktop);
        m_status.SetBounds(24, 464, 336, 66);
        m_status.ForeColor = Soft;
        m_status.TextAlign = ContentAlignment.MiddleLeft;
        Controls.Add(m_status);
        m_go.SetBounds(372, 474, 164, 44);
        m_go.FlatStyle = FlatStyle.Flat;
        m_go.FlatAppearance.BorderSize = 0;
        m_go.BackColor = Blue;
        m_go.Font = new Font("Segoe UI Semibold", 11);
        m_go.Text = T.X("Install", "Instalar");
        m_language.Text = T.X("Español", "English");
        m_language.SetBounds(436, 18, 100, 24);
        m_language.TextAlign = ContentAlignment.MiddleRight;
        m_language.LinkColor = m_language.ActiveLinkColor = Color.FromArgb(110, 180, 245);
        m_language.LinkBehavior = LinkBehavior.HoverUnderline;
        m_language.LinkClicked += delegate { if (m_busy) return; T.Spanish = !T.Spanish; Program.s_again = true; Close(); };
        Controls.Add(m_language);
        m_language.BringToFront();
        m_go.Click += delegate { OnMainClick(); };
        Shown += delegate { if (m_resumed) Install(); }; // continuing after the reboot
        Controls.Add(m_go);
        ResumeLayout(false);
        PerformAutoScale();
        Steps.Notify = delegate(string t) { if (IsHandleCreated) BeginInvoke((Action)delegate { m_status.ForeColor = Soft; m_status.Text = t; }); };
        foreach (var s in m_steps)
        {
            bool have = s.IsDone();
            s.Box.Checked = !have;
            if (have) { s.Box.AutoCheck = false; Mark(s, T.X("Installed", "Ya instalado"), Green); }
        }
    }
    Label AddLabel(string text, int x, int y, int w, int h, Font font, Color color)
    {
        var l = new Label { Text = text, Font = font, ForeColor = color };
        l.SetBounds(x, y, w, h);
        Controls.Add(l);
        return l;
    }
    static void Mark(Step s, string text, Color color) { s.State.Text = text; s.State.ForeColor = color; }
    void OnMainClick()
    {
        if (m_busy) { File.WriteAllText(m_cancel, ""); m_go.Enabled = false; m_status.Text = T.X("Cancelling...", "Cancelando..."); return; }
        if (!m_done) { Install(); return; }
        if (m_restart) Process.Start(new ProcessStartInfo("shutdown.exe", "/r /t 0") { UseShellExecute = false, CreateNoWindow = true });
        else Process.Start("explorer.exe", "\"" + Path.Combine(Steps.Target, "Padghost.exe") + "\""); // through Explorer: it inherits nothing
        Close();
    }
    // If only the reboot for virtualization was missing and it's done, the problem is in the BIOS.
    void Install()
    {
        if (m_busy) return;
        if (m_resumed && !Steps.HasVirtualization())
        {
            m_status.ForeColor = Red;
            m_status.Text = T.X("Virtualization is off in your PC's BIOS (Intel VT-x or AMD SVM). Turn it on and try again.", "Falta activar la virtualización en la BIOS de tu PC (Intel VT-x o AMD SVM). Actívala y prueba otra vez.");
            m_go.Text = T.X("Try again", "Probar otra vez");
            return;
        }
        var todo = m_steps.FindAll(delegate(Step s) { return s.Box.Checked && !s.IsDone(); });
        File.Delete(m_cancel);
        m_busy = true;
        m_go.Enabled = m_desktop.AutoCheck = false; // without Enabled: Windows paints the text almost black
        foreach (var s in m_steps) s.Box.AutoCheck = false;
        new Thread(delegate()
        {
            string problem = null, extra = null;
            bool restart = false;
            try
            {
                if (todo.Exists(delegate(Step s) { return s.Id == "app"; }))
                {
                    State("app", T.X("In progress...", "En curso..."), Soft);
                    Steps.CopyApp();
                    Steps.Register(m_desktop.Checked);
                    m_copied = true;
                    State("app", T.X("Done", "Listo"), Green);
                }
                var admin = todo.FindAll(delegate(Step s) { return s.Id != "app"; }).ConvertAll(delegate(Step s) { return s.Id; });
                if (admin.Count > 0)
                {
                    Steps.Notify(T.X("Windows will ask for permission once.", "Windows te pedirá permiso una vez."));
                    bool end = Helper.Request((T.Spanish ? "es," : "") + string.Join(",", admin.ToArray()), m_cancel, "", true, delegate(string kind, string id, string text)
                    {
                        if (kind == "TEXT") { Steps.Notify(text); Cancelable(text.Contains("Linux")); }
                        if (kind == "START") { State(id, T.X("In progress...", "En curso..."), Soft); Cancelable(false); }
                        if (kind == "DONE") State(id, id == "connection" && !Steps.HasConnection() ? T.X("After restart", "Tras reiniciar") : T.X("Done", "Listo"), Green);
                        if (kind == "FAILED") { State(id, T.X("Not installed", "No instalado"), Red); if (id == "virtual" || id == "connection") problem = text; else extra = text; }
                        if (kind == "END") restart = text == "reboot";
                    });
                    if (!end) problem = T.X("Setup closed before finishing. Try again.", "La instalación se ha cerrado antes de terminar. Prueba otra vez.");
                }
            }
            catch (Failure e) { problem = e.Message; }
            catch (Exception e) { problem = T.X("Something went wrong: ", "Algo ha fallado: ") + e.Message; }
            bool pending = problem == null && !Steps.HasConnection();
            if (pending && !restart) problem = T.X("The GamePad connection is not ready. Try again.", "La conexión con el mando no ha quedado lista. Prueba otra vez.");
            if (problem == null && restart && pending) try { Steps.ContinueAfterReboot(); } catch (UnauthorizedAccessException) { }
            BeginInvoke((Action)delegate
            {
                m_busy = false;
                m_go.Enabled = true;
                m_done = problem == null;
                m_restart = restart;
                m_status.ForeColor = problem != null || extra != null ? Red : TextColor;
                m_status.Text = problem ?? extra ?? (!restart ? T.X("All done.", "Todo listo.") : pending ? T.X("Your PC needs a restart. Setup will continue by itself afterwards.", "Falta reiniciar el PC. Después, la instalación seguirá sola.") : T.X("Done. Restart your PC before opening the app.", "Listo. Reinicia el PC antes de abrir la app."));
                m_go.Text = !m_done ? T.X("Try again", "Probar otra vez") : restart ? T.X("Restart now", "Reiniciar ahora") : T.X("Open", "Abrir");
                if (!m_done) { m_desktop.AutoCheck = true; foreach (var s in m_steps) s.Box.AutoCheck = s.Optional && !s.IsDone(); }
            });
        }) { IsBackground = true }.Start();
    }
    void State(string id, string text, Color color) { BeginInvoke((Action)delegate { Mark(m_steps.Find(delegate(Step s) { return s.Id == id; }), text, color); }); }
    void Cancelable(bool yes) { BeginInvoke((Action)delegate { if (!m_busy || File.Exists(m_cancel)) return; m_go.Text = yes ? T.X("Cancel", "Cancelar") : T.X("Installing...", "Instalando..."); m_go.Enabled = yes; }); }
    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        if (m_busy && e.CloseReason == CloseReason.UserClosing)
        {
            e.Cancel = true;
            MessageBox.Show(this, m_go.Enabled ? T.X("Press Cancel to stop the setup.", "Pulsa Cancelar para parar la instalación.") : T.X("Wait for the current step to finish.", "Espera a que termine el paso actual."), Text, MessageBoxButtons.OK, MessageBoxIcon.Information);
        }
        base.OnFormClosing(e);
    }
    public void Screenshot(string file)
    {
        Show();
        Application.DoEvents();
        using (var b = new Bitmap(Width, Height)) { DrawToBitmap(b, new Rectangle(Point.Empty, Size)); b.Save(file); }
    }
}

static class Program
{
    // Tests: copies and removes the app in a separate folder, without touching the registry or shortcuts.
    static int Test(string dir, string url, string hash)
    {
        var log = new StringBuilder();
        int bad = 0;
        Steps.Testing = true;
        Action<string, bool> check = delegate(string name, bool ok) { log.AppendLine("  " + name.PadRight(48) + (ok ? "ok" : "BAD")); if (!ok) ++bad; };
        Steps.Target = Path.Combine(dir, "Padghost");
        try
        {
            Steps.CopyApp();
            check("includes the webcam", File.Exists(Path.Combine(Steps.Target, @"motor\PadghostCamara.dll")));
            check("copies the app", Steps.HasApp() && File.Exists(Path.Combine(Steps.Target, @"motor\adaptadores.txt")) && File.Exists(Path.Combine(Steps.Target, @"pantalla\instalar.ps1")));
            check("contains nobody's data", !Directory.Exists(Path.Combine(Steps.Target, "datos")) && Directory.GetFiles(Steps.Target, "*.raw", SearchOption.AllDirectories).Length == 0);
            Directory.CreateDirectory(Path.Combine(Steps.Target, "datos"));
            File.WriteAllText(Path.Combine(Steps.Target, @"datos\emparejamiento.raw"), "x");
            Steps.CopyApp();
            check("keeps the pairing when updating", File.Exists(Path.Combine(Steps.Target, @"datos\emparejamiento.raw")));
            string file = Steps.Download(url, "test.zip", hash);
            check("downloads and checks", File.Exists(file));
            Steps.PlaceDriver(file, Path.Combine(Steps.Target, "pantalla"));
            check("extracts the screen driver", File.Exists(Path.Combine(Steps.Target, @"pantalla\driver\MttVDD.inf")));
            Steps.DeleteFolder(Path.GetDirectoryName(file));
            bool refused = false;
            try { Steps.Download(url, "test.zip", new string('0', 64)); } catch (Failure) { refused = true; }
            check("rejects a different file", refused);
            refused = false;
            try { Steps.Download(url + "x", "test.zip", hash); } catch (Failure) { refused = true; }
            check("warns if it can't download", refused);
            T.Spanish = true;
            check("translates the Linux progress", Steps.Progress("BARISTA_PROGRESS {\"stage\":1,\"message\":\"Downloading Ubuntu (296 of 592 MiB)\",\"value\":310642176,\"maximum\":621284352}") == "Descargando Linux (parte 1 de 3): 50 %");
            check("translates the drivers' progress", Steps.Progress("BARISTA_PROGRESS {\"stage\":3,\"message\":\"Downloading Linux package 31 of 120\",\"value\":30,\"maximum\":120}") == "Descargando paquetes de Linux (parte 3 de 3): 25 %");
            T.Spanish = false;
            check("and in English", Steps.Progress("BARISTA_PROGRESS {\"stage\":3,\"message\":\"Downloading Linux package 31 of 120\",\"value\":30,\"maximum\":120}") == "Downloading Linux packages (part 3 of 3): 25 %");
            File.WriteAllText(Path.Combine(Steps.Target, @"motor\mine.txt"), "x");
            Steps.Remove(false);
            check("keeps the data when removing, if asked", !Steps.HasApp() && File.Exists(Path.Combine(Steps.Target, @"datos\emparejamiento.raw")));
            check("doesn't delete other people's files when removing", File.Exists(Path.Combine(Steps.Target, @"motor\mine.txt")));
            Steps.Remove(true);
            check("or deletes them if asked", !Directory.Exists(Path.Combine(Steps.Target, "datos")));
        }
        catch (Exception e) { log.AppendLine(e.ToString()); ++bad; }
        log.AppendLine("detects: Barista=" + Steps.HasBarista() + " usbipd=" + Steps.HasUsbipd() + " virtualization=" + Steps.HasVirtualization() + " controller=" + Steps.HasController() + " screen=" + Steps.HasScreen() + " priority=" + Steps.HasPriority() + " webcam=" + Steps.HasWebcam());
        log.AppendLine("failures: " + bad);
        File.WriteAllText(Path.Combine(dir, "result.txt"), log.ToString());
        return bad;
    }
    // As administrator: really sets and removes the priority and the webcam, and leaves them installed.
    static int TestSystem(string file)
    {
        var log = new StringBuilder();
        int bad = 0;
        Action<string, bool> check = delegate(string name, bool ok) { log.AppendLine("  " + name.PadRight(48) + (ok ? "ok" : "BAD")); if (!ok) ++bad; };
        const string options = @"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options\usbipd.exe";
        try
        {
            bool before = Steps.HasPriority(), ours = Steps.IsOurs();
            Steps.RemoveSystemParts();
            check("removes the webcam", !Steps.HasWebcam());
            check("respects a priority set by someone else", Steps.HasPriority() == (before && !ours));
            using (var k = Registry.LocalMachine.OpenSubKey(options + @"\PerfOptions", true)) if (k != null) k.DeleteValue("CpuPriorityClass", false);
            Steps.SetPriority();
            check("sets the priority and remembers it", Steps.HasPriority() && Steps.IsOurs());
            foreach (var p in Process.GetProcessesByName("usbipd")) using (p) check("the running usbipd already has high priority", p.PriorityClass == ProcessPriorityClass.High);
            Steps.RemoveSystemParts();
            check("removes its own and leaves nothing behind", !Steps.HasPriority() && !Steps.HasSystemParts());
            Steps.InstallWebcam();
            check("installs the webcam", Steps.HasWebcam());
            Steps.InstallWebcam();
            check("and over the previous one", Steps.HasWebcam());
        }
        catch (Exception e) { log.AppendLine(e.ToString()); ++bad; }
        try { Steps.SetPriority(); } catch (Exception e) { log.AppendLine(e.ToString()); ++bad; }
        check("everything ends up installed", Steps.HasPriority() && Steps.HasWebcam());
        log.AppendLine("failures: " + bad);
        File.WriteAllText(file, log.ToString());
        return bad;
    }
    // Really prepares Barista's Linux in a copy, the same way the installation does.
    static int TestLinux(string runtime, string log)
    {
        Steps.Barista = runtime;
        var o = new StringBuilder();
        string last = "";
        o.AppendLine("before: Linux=" + Steps.HasLinux());
        bool end = Helper.Request("linux", Path.Combine(runtime, "cancel"), " \"" + runtime + "\"", false, delegate(string kind, string id, string text)
        {
            if (kind + text != last) o.AppendLine("  " + kind + " " + text);
            last = kind + text;
            File.WriteAllText(log, o.ToString());
        });
        o.AppendLine("finished=" + end + " after: Linux=" + Steps.HasLinux());
        File.WriteAllText(log, o.ToString());
        return end && Steps.HasLinux() ? 0 : 1;
    }
    public static bool s_again;
    [STAThread]
    static int Main(string[] args)
    {
        T.Read(Path.Combine(Steps.Target, "datos"));
        ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        if (args.Length == 4 && args[0] == "--test") return Test(args[1], args[2], args[3]);
        if (args.Length == 2 && args[0] == "--test-system") return TestSystem(args[1]);
        if (args.Length == 2 && args[0] == "--screenshot") { new MainWindow(false).Screenshot(args[1]); return 0; }
        if (args.Length == 3 && args[0] == "--screenshot") { T.Spanish = args[2] == "es"; new MainWindow(false).Screenshot(args[1]); return 0; }
        if (args.Length >= 4 && args[0] == "--admin") { if (args.Length == 5) { if (Steps.IsAdmin()) return 2; Steps.Barista = args[4]; } return Helper.Work(args[1], args[2], args[3]); }
        if (args.Length == 3 && args[0] == "--test-linux") return TestLinux(args[1], args[2]);
        if (args.Length == 1 && args[0] == "--uninstall")
        {
            Steps.Target = Path.GetDirectoryName(Application.ExecutablePath);
            if (!File.Exists(Path.Combine(Steps.Target, "Padghost.exe"))) return 1;
            var answer = MessageBox.Show(T.X("Padghost will be removed.\n\nDelete your GamePad's pairing too?\n\nBarista, usbipd-win, ViGEmBus and the virtual screen stay: remove them separately.", "Se quitará Padghost.\n\n¿Quieres borrar también el emparejamiento de tu mando?\n\nBarista, usbipd-win, ViGEmBus y la pantalla virtual no se tocan: se quitan aparte."),
                T.X("Uninstall Padghost", "Desinstalar Padghost"), MessageBoxButtons.YesNoCancel, MessageBoxIcon.Question, MessageBoxDefaultButton.Button2);
            if (answer == DialogResult.Cancel) return 0;
            try
            {
                Steps.Remove(answer == DialogResult.Yes);
                bool left = false;
                if (Steps.HasSystemParts()) // the webcam and the USB priority: Windows asks for permission
                    try { Helper.Request("remove", Path.Combine(Path.GetTempPath(), "Padghost-cancel"), "", true, delegate { }); left = Steps.HasSystemParts(); } catch (Failure) { left = true; }
                if (left) MessageBox.Show(T.X("The webcam and the USB priority were not removed, because they need administrator permission. They do no harm. To remove them, run the installer and uninstall again.", "La webcam y la prioridad del USB no se han quitado, porque hace falta permiso de administrador. No molestan. Para quitarlas, instala y desinstala otra vez."), "Padghost");
                Steps.Unregister();
            }
            catch (Failure e) { MessageBox.Show(e.Message, "Padghost"); return 1; }
            return 0;
        }
        do { s_again = false; Application.Run(new MainWindow(args.Length == 1 && args[0] == "--continue")); } while (s_again);
        return 0;
    }
}
