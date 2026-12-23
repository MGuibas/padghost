// Instalador de Padghost: copia la app y prepara lo que falte (Barista, usbipd-win, virtualizacion y extras).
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
[assembly: AssemblyVersion("0.1.0.0")]

class Fallo : Exception { public Fallo(string text) : base(text) { } }

static class Pasos
{
    const string Clave = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\Padghost";
    static readonly string Programas = Environment.GetEnvironmentVariable("ProgramW6432") ?? Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
    public static string Barista = Path.Combine(Programas, @"Barista\runtime");
    static readonly string Usbipd = Path.Combine(Programas, @"usbipd-win\usbipd.exe");
    static readonly string Sistema = Environment.GetFolderPath(Environment.SpecialFolder.System);
    static readonly string PowerShell = Path.Combine(Sistema, @"WindowsPowerShell\v1.0\powershell.exe");
    public static string Destino = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), @"Programs\Padghost");
    public static Action<string> Avisar = delegate { };
    public static bool Reiniciar, Prueba;

    [DllImport("WinHvPlatform.dll")] static extern int WHvGetCapability(int code, out int value, int size, out int written);

    public static bool HayApp() { return File.Exists(Path.Combine(Destino, "Padghost.exe")); }
    public static bool HayBarista() { return File.Exists(Path.Combine(Barista, @"provision\recipe.json")); }
    // Barista no trae su Linux al instalarse: se prepara despues y son estos dos discos.
    public static bool HayLinux()
    {
        string recipe = Path.Combine(Barista, @"provision\recipe.json");
        if (!File.Exists(recipe)) return false;
        string text = File.ReadAllText(recipe);
        var guest = Regex.Match(text, "\"backendId\"\\s*:\\s*\"([0-9a-f]{64})\"");
        var system = Regex.Match(text, "\"environmentId\"\\s*:\\s*\"([0-9a-f]{64})\"");
        return guest.Success && File.Exists(Path.Combine(Barista, "guest-" + guest.Groups[1].Value + ".qcow2")) &&
            (!system.Success || File.Exists(Path.Combine(Barista, "environment-" + system.Groups[1].Value + ".qcow2")));
    }
    public static bool HayConexion() { return HayBarista() && HayUsbipd() && HayLinux(); }
    public static bool HayUsbipd() { return File.Exists(Usbipd); }
    public static bool HayVirtualizacion()
    {
        try { int value, n; return WHvGetCapability(0, out value, 4, out n) == 0 && value != 0; }
        catch (DllNotFoundException) { return false; }
        catch (EntryPointNotFoundException) { return false; }
    }
    public static bool HayMando()
    {
        using (var k = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Services\ViGEmBus")) return k != null;
    }
    public static bool HayPantalla()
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

    public static string Huella(string file)
    {
        using (var sha = SHA256.Create())
        using (var f = File.OpenRead(file)) return BitConverter.ToString(sha.ComputeHash(f)).Replace("-", "").ToLowerInvariant();
    }
    public static bool EsAdmin() { return new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator); }
    // Con permisos de administrador, la carpeta solo la pueden cambiar administradores: asi
    // nadie puede sustituir un archivo entre que se comprueba y se ejecuta.
    static string Temporal()
    {
        string dir = Path.Combine(Path.GetTempPath(), "Padghost-" + Guid.NewGuid().ToString("N"));
        if (!EsAdmin()) { Directory.CreateDirectory(dir); return dir; }
        var acl = new DirectorySecurity();
        acl.SetAccessRuleProtection(true, false);
        foreach (var who in new[] { WellKnownSidType.BuiltinAdministratorsSid, WellKnownSidType.LocalSystemSid })
            acl.AddAccessRule(new FileSystemAccessRule(new SecurityIdentifier(who, null), FileSystemRights.FullControl,
                InheritanceFlags.ContainerInherit | InheritanceFlags.ObjectInherit, PropagationFlags.None, AccessControlType.Allow));
        acl.SetOwner(new SecurityIdentifier(WellKnownSidType.BuiltinAdministratorsSid, null));
        Directory.CreateDirectory(dir, acl);
        return dir;
    }
    // Descarga y comprueba: si el archivo no es exactamente el esperado, no se usa.
    public static string Descargar(string url, string name, string hash)
    {
        string dir = Temporal(), file = Path.Combine(dir, name);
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
                    if (part != last) { last = part; Avisar(T.X("Downloading ", "Descargando ") + name + "... " + part + " %"); }
                }
                if (total > 0 && done != total) throw new Fallo(T.X("The download of " + name + " was cut off. Try again.", "La descarga de " + name + " se ha cortado. Prueba otra vez."));
            }
        }
        catch (WebException e) { Borrar(dir); throw new Fallo(T.X("Could not download ", "No se ha podido descargar ") + name + ": " + e.Message); }
        catch (IOException e) { Borrar(dir); throw new Fallo(T.X("Could not download ", "No se ha podido descargar ") + name + ": " + e.Message); }
        if (Huella(file) != hash) { Borrar(dir); throw new Fallo(name + T.X(" is not the expected file. It was not installed.", " no es el archivo esperado. No se ha instalado.")); }
        return file;
    }
    public static void Borrar(string temp)
    {
        try { Directory.Delete(temp, true); } catch (IOException) { } catch (UnauthorizedAccessException) { }
    }
    // Sin ventanas. "line" recibe lo que escribe el programa.
    static int Ejecutar(string exe, string args, Action<string> line)
    {
        var info = new ProcessStartInfo(exe, args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true, WorkingDirectory = Sistema };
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
        return Ejecutar(PowerShell, "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + file + "\" " + args, line);
    }

    static bool Abierta()
    {
        try { using (EventWaitHandle.OpenExisting("Padghost.Salir")) return true; } catch (WaitHandleCannotBeOpenedException) { return false; }
    }
    static void CerrarApp()
    {
        if (Prueba || !Abierta()) return;
        Avisar(T.X("Closing Padghost...", "Cerrando Padghost..."));
        using (var e = EventWaitHandle.OpenExisting("Padghost.Salir")) e.Set();
        for (int i = 0; i < 180 && Abierta(); ++i) Thread.Sleep(500);
        if (Abierta()) throw new Fallo(T.X("Close Padghost and try again.", "Cierra Padghost y prueba otra vez."));
        Thread.Sleep(500);
    }
    static List<string> Archivos()
    {
        var list = new List<string>();
        using (var zip = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip")))
            foreach (var e in zip.Entries) if (e.Name != "") list.Add(e.FullName.Replace('/', '\\'));
        return list;
    }
    public static void Copiar()
    {
        CerrarApp();
        Avisar(T.X("Copying the app...", "Copiando la app..."));
        using (var zip = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip")))
            foreach (var e in zip.Entries)
            {
                if (e.Name == "") continue;
                string file = Path.Combine(Destino, e.FullName.Replace('/', '\\'));
                Directory.CreateDirectory(Path.GetDirectoryName(file));
                e.ExtractToFile(file, true);
            }
    }
    public static void Registrar(bool desktop)
    {
        T.Guardar(Path.Combine(Destino, "datos"));
        string exe = Path.Combine(Destino, "Padghost.exe"), remove = Path.Combine(Destino, "Desinstalar.exe"), me = Application.ExecutablePath;
        if (!string.Equals(me, remove, StringComparison.OrdinalIgnoreCase)) File.Copy(me, remove, true);
        AccesoDirecto(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), "Padghost.lnk"), exe);
        if (desktop) AccesoDirecto(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), "Padghost.lnk"), exe);
        using (var k = Registry.CurrentUser.CreateSubKey(Clave))
        {
            k.SetValue("DisplayName", "Padghost");
            k.SetValue("DisplayVersion", "0.1.0");
            k.SetValue("DisplayIcon", exe);
            k.SetValue("InstallLocation", Destino);
            k.SetValue("UninstallString", "\"" + remove + "\" --desinstalar");
            k.SetValue("NoModify", 1);
            k.SetValue("NoRepair", 1);
        }
    }
    static void AccesoDirecto(string link, string exe)
    {
        object shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell"));
        object s = shell.GetType().InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, shell, new object[] { link });
        s.GetType().InvokeMember("TargetPath", BindingFlags.SetProperty, null, s, new object[] { exe });
        s.GetType().InvokeMember("WorkingDirectory", BindingFlags.SetProperty, null, s, new object[] { Path.GetDirectoryName(exe) });
        s.GetType().InvokeMember("Save", BindingFlags.InvokeMethod, null, s, null);
    }

    // Todo lo que necesita Barista, sin abrir ninguna ventana suya. "cancel" es un archivo: si aparece, se para.
    public static void InstalarConexion(string cancel)
    {
        string last = "";
        Action<string> keep = delegate(string t) { if (t.Trim() != "") last = t.Trim(); };
        if (!HayBarista())
        {   // la version con la que esta probado todo; --install-only es su modo sin ventanas
            string file = Descargar("https://github.com/ProjectBarista/Barista/releases/download/build-0.2.110/BaristaSetup.exe", "BaristaSetup.exe",
                "1a303926b08b2beaeaf9dfba6bfcee6740697ab2721e9ba44f7eceaaa9d47646");
            Avisar(T.X("Installing Barista...", "Instalando Barista..."));
            int code;
            try { code = Ejecutar(file, "--install-only", keep); } finally { Borrar(Path.GetDirectoryName(file)); }
            if (code == 3010) Reiniciar = true;
            if (!HayBarista()) throw new Fallo(T.X("Barista could not be installed (code ", "Barista no se ha podido instalar (código ") + code + "). " + last);
        }
        if (!HayUsbipd())
        {   // Barista ya trae el instalador original de usbipd-win y comprueba su firma
            Avisar(T.X("Installing usbipd-win...", "Instalando usbipd-win..."));
            int code = Script(Path.Combine(Barista, @"usb\setup-usb.ps1"), "", keep);
            if (code == 3010) Reiniciar = true;
            else if (code != 0) throw new Fallo(T.X("usbipd-win could not be installed. ", "usbipd-win no se ha podido instalar. ") + last);
        }
        if (!HayLinux() && HayVirtualizacion()) PrepararLinux(cancel); // sin virtualizacion, tras reiniciar
    }
    // A veces Linux se bloquea al arrancar y Barista esperaria hora y media: lo vigilamos y se repite.
    // La descarga ya hecha se aprovecha.
    public static void PrepararLinux(string cancel)
    {
        string dir = Temporal();
        try
        {
            for (int turn = 1; ; ++turn)
            {
                string last = "", stop = Path.Combine(dir, "parar-" + turn);
                foreach (string log in Registros) File.Delete(Path.Combine(Barista, "provision", log));
                Avisar(T.X("Preparing Linux...", "Preparando Linux..."));
                bool blocked = false;
                using (var done = new ManualResetEvent(false))
                {
                    var watch = new Thread(delegate()
                    {
                        while (!done.WaitOne(100))
                        {
                            RelojPreciso();
                            blocked = Bloqueado();
                            if (blocked || File.Exists(cancel)) { File.WriteAllText(stop, ""); return; }
                        }
                    }) { IsBackground = true };
                    watch.Start();
                    int code;
                    try
                    {
                        code = Script(Path.Combine(Barista, @"provision\provision-guest.ps1"), "-CancelFile \"" + stop + "\"", delegate(string t)
                        {
                            string progress = Progreso(t);
                            if (progress != null) Avisar(progress); else if (t.Trim() != "") last = t.Trim();
                        });
                    }
                    finally { done.Set(); watch.Join(); }
                    if (File.Exists(cancel)) throw new Fallo(T.X("Cancelled. Press the button to continue where it stopped.", "Has cancelado la preparación. Pulsa el botón para seguir donde se quedó."));
                    if (code == 0 && HayLinux()) return;
                }
                if (!blocked)
                    throw new Fallo(last.Contains("7 GiB") ? T.X("7 GB of free disk space are needed to prepare Linux.", "Hacen falta 7 GB libres en el disco para preparar Linux.") : T.X("Linux could not be prepared. ", "No se ha podido preparar Linux. ") + last);
                if (turn == 8) throw new Fallo(T.X("Linux keeps freezing at startup. Restart your PC and try again: the download is kept.", "Linux se bloquea al arrancar. Reinicia el PC y prueba otra vez: la descarga se conserva."));
                Avisar(T.X("Linux froze at startup. Retrying (" + (turn + 1) + " of 8)...", "Linux se ha bloqueado al arrancar. Repitiendo (" + (turn + 1) + " de 8)..."));
            }
        }
        finally { Borrar(dir); }
    }
    static readonly string[] Registros = { "prepare-console.log", "update-console.log", "check-console.log" };
    static bool Bloqueado()
    {
        foreach (string log in Registros)
            try
            {
                using (var f = new FileStream(Path.Combine(Barista, "provision", log), FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
                {   // basta el final: tras el bloqueo no se escribe nada mas
                    f.Position = Math.Max(0, f.Length - 16384);
                    if (new StreamReader(f, Encoding.ASCII).ReadToEnd().Contains("Kernel panic")) return true;
                }
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        return false;
    }
    // Windows 11 da un reloj impreciso a los programas sin ventana, y Linux lo comprueba al arrancar.
    [StructLayout(LayoutKind.Sequential)] struct Ahorro { public uint Version, Control, Estado; }
    [DllImport("kernel32.dll")] static extern bool SetProcessInformation(IntPtr process, int kind, ref Ahorro info, int size);
    static readonly List<int> Ajustados = new List<int>();
    static void RelojPreciso()
    {
        foreach (var p in Process.GetProcessesByName("qemu-system-x86_64"))
            using (p)
                try
                {
                    if (Ajustados.Contains(p.Id) || !p.MainModule.FileName.StartsWith(Barista, StringComparison.OrdinalIgnoreCase)) continue;
                    var info = new Ahorro { Version = 1, Control = 5, Estado = 0 };
                    SetProcessInformation(p.Handle, 4, ref info, Marshal.SizeOf(typeof(Ahorro)));
                    Ajustados.Add(p.Id);
                }
                catch (System.ComponentModel.Win32Exception) { }
                catch (InvalidOperationException) { }
    }
    // Traduce los avisos de Barista: BARISTA_PROGRESS {"stage":1,"message":"...","value":1,"maximum":2}
    public static string Progreso(string line)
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
    public static void ActivarVirtualizacion()
    {
        Avisar(T.X("Turning on Windows virtualization...", "Activando la virtualización de Windows..."));
        int code = Ejecutar(Path.Combine(Sistema, "dism.exe"), "/online /enable-feature /featurename:HypervisorPlatform /all /norestart /quiet", delegate { });
        if (code != 0 && code != 3010) throw new Fallo(T.X("Virtualization could not be turned on (code ", "No se ha podido activar la virtualización (código ") + code + ").");
        if (!HayVirtualizacion()) Reiniciar = true;
    }
    public static void InstalarMando()
    {
        string file = Descargar("https://github.com/nefarius/ViGEmBus/releases/download/v1.22.0/ViGEmBus_1.22.0_x64_x86_arm64.exe", "ViGEmBus.exe",
            "89220a7865076b342892f98865f3499fb7c4cfd673159e89d352c360fd014c6a");
        Avisar(T.X("Installing the Xbox controller...", "Instalando el mando de Xbox..."));
        int code;
        try { code = Ejecutar(file, "/exenoui /qn /norestart", delegate { }); } finally { Borrar(Path.GetDirectoryName(file)); }
        if (code == 3010) Reiniciar = true;
        if (!HayMando()) throw new Fallo(T.X("The Xbox controller was not installed (code " + code + "). It's optional: you can continue without it.", "El mando de Xbox no se ha instalado (código " + code + "). Es opcional: puedes seguir sin él."));
    }
    public static void InstalarPantalla()
    {
        string zip = Descargar("https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip", "PantallaVirtual.zip",
            "9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066");
        string dir = Path.GetDirectoryName(zip);
        try
        {
            PonerDriver(zip, dir);
            using (var app = new ZipArchive(Assembly.GetExecutingAssembly().GetManifestResourceStream("app.zip")))
                foreach (string f in new[] { "instalar.ps1", "vdd_settings.xml" }) app.GetEntry("pantalla/" + f).ExtractToFile(Path.Combine(dir, f));
            Avisar(T.X("Installing the GamePad screen...", "Instalando la pantalla del GamePad..."));
            Script(Path.Combine(dir, "instalar.ps1"), "", delegate { });
        }
        finally { Borrar(dir); }
        if (!HayPantalla()) throw new Fallo(T.X("The GamePad's own screen was not installed. It's optional: you can continue without it.", "La pantalla propia no se ha instalado. Es opcional: puedes seguir sin ella."));
    }
    public static void PonerDriver(string file, string where)
    {
        string dir = Path.Combine(where, "driver");
        Directory.CreateDirectory(dir);
        using (var zip = ZipFile.OpenRead(file))
            foreach (var e in zip.Entries)
                if (e.Name.StartsWith("MttVDD.", StringComparison.OrdinalIgnoreCase)) e.ExtractToFile(Path.Combine(dir, e.Name), true);
        foreach (string f in new[] { "MttVDD.inf", "MttVDD.dll", "MttVDD.cat" })
            if (!File.Exists(Path.Combine(dir, f))) throw new Fallo(f + T.X(" is missing from the virtual screen download.", " falta en la descarga de la pantalla virtual."));
    }

    // Tras reiniciar, Windows abre una vez el instalador para seguir.
    public static void SeguirAlReiniciar()
    {
        using (var k = Registry.CurrentUser.CreateSubKey(@"Software\Microsoft\Windows\CurrentVersion\RunOnce"))
            k.SetValue("Padghost", "\"" + Path.Combine(Destino, "Desinstalar.exe") + "\" --continuar");
    }

    // Quita solo lo que puso el instalador. Nunca borra una carpeta entera con cosas de otros.
    public static void Quitar(bool data)
    {
        CerrarApp();
        foreach (string f in Archivos()) Uno(Path.Combine(Destino, f));
        foreach (string f in new[] { @"motor\principal.txt", @"motor\resolucion.txt", @"pantalla\instalar.log", @"pantalla\driver\MttVDD.inf", @"pantalla\driver\MttVDD.dll", @"pantalla\driver\MttVDD.cat" })
            Uno(Path.Combine(Destino, f));
        if (data) Borrar(Path.Combine(Destino, "datos"));
        foreach (string d in new[] { @"pantalla\driver", "pantalla", "motor" })
            try { Directory.Delete(Path.Combine(Destino, d)); } catch (IOException) { }
    }
    static void Uno(string file) { try { File.Delete(file); } catch (IOException) { } catch (UnauthorizedAccessException) { } }
    public static void Olvidar()
    {
        Uno(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), "Padghost.lnk"));
        Uno(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), "Padghost.lnk"));
        Registry.CurrentUser.DeleteSubKeyTree(Clave, false);
        // Este mismo archivo se borra al cerrarse; la carpeta, solo si queda vacia.
        string me = Path.Combine(Destino, "Desinstalar.exe");
        Process.Start(new ProcessStartInfo(Path.Combine(Sistema, "cmd.exe"), "/c ping -n 3 127.0.0.1 >nul & del \"" + me + "\" & rmdir \"" + Destino + "\"") { UseShellExecute = false, CreateNoWindow = true });
    }
}

// La parte que necesita administrador: este mismo programa, abierto una sola vez con permiso.
// Cuenta por una tuberia lo que va haciendo, en lineas "tipo|paso|texto".
static class Ayudante
{
    public static int Trabajar(string pipe, string steps, string cancel)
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
            Pasos.Avisar = delegate(string t) { say("TEXTO", t); };
            SetThreadExecutionState(0x80000001); // que el PC no se suspenda a medias
            foreach (string step in steps.Split(','))
            {
                if (step == "es") { T.Es = true; continue; }
                current = step;
                say("EMPIEZA", "");
                try
                {
                    if (step == "virtual") Pasos.ActivarVirtualizacion();
                    if (step == "conexion") Pasos.InstalarConexion(cancel);
                    if (step == "mando") Pasos.InstalarMando();
                    if (step == "pantalla") Pasos.InstalarPantalla();
                    if (step == "linux") Pasos.PrepararLinux(cancel); // solo pruebas
                    say("LISTO", "");
                }
                catch (Fallo e) { say("FALLO", e.Message); if (step == "virtual" || step == "conexion") break; }
                catch (Exception e) { say("FALLO", T.X("Something went wrong: ", "Algo ha fallado: ") + e.Message); if (step == "virtual" || step == "conexion") break; }
            }
            say("FIN", Pasos.Reiniciar ? "reiniciar" : "");
        }
        return 0;
    }
    [DllImport("kernel32.dll")] static extern uint SetThreadExecutionState(uint flags);

    // Lo abre y va pasando cada linea. Devuelve false si se cierra sin terminar.
    public static bool Pedir(string steps, string cancel, string extra, bool admin, Action<string, string, string> line)
    {
        string name = "Padghost-" + Guid.NewGuid().ToString("N");
        using (var server = new NamedPipeServerStream(name, PipeDirection.In, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous))
        {
            Process p;
            try { p = Process.Start(new ProcessStartInfo(Application.ExecutablePath, "--admin " + name + " " + steps + " \"" + cancel + "\"" + extra) { UseShellExecute = true, Verb = admin ? "runas" : "" }); }
            catch (System.ComponentModel.Win32Exception) { throw new Fallo(T.X("Administrator permission is needed to install. Press the button to try again.", "Hace falta tu permiso de administrador para instalar. Pulsa el botón para probar otra vez.")); }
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
                        end |= part[0] == "FIN";
                        line(part[0], part[1], part[2]);
                    }
                }
                return end;
            }
        }
    }
}

class Paso
{
    public string Id, Nombre, Nota;
    public bool Opcional;
    public Func<bool> Esta;
    public CheckBox Casilla;
    public Label Estado;
}

class Ventana : Form
{
    static readonly Color Fondo = Color.FromArgb(20, 24, 32), Texto = Color.White, Suave = Color.FromArgb(178, 187, 204),
        Azul = Color.FromArgb(0, 120, 215), Verde = Color.FromArgb(70, 200, 120), Rojo = Color.FromArgb(255, 120, 110);
    readonly List<Paso> m_steps = new List<Paso>();
    readonly Label m_status = new Label();
    readonly Button m_go = new Button();
    readonly CheckBox m_desktop = new CheckBox();
    readonly LinkLabel m_language = new LinkLabel();
    readonly string m_cancel = Path.Combine(Path.GetTempPath(), "Padghost-cancelar-" + Guid.NewGuid().ToString("N"));
    readonly bool m_resumed;
    bool m_busy, m_done, m_copied, m_restart;

    public Ventana(bool resumed)
    {
        m_resumed = resumed;
        Text = T.X("Install Padghost", "Instalar Padghost");
        SuspendLayout();
        AutoScaleDimensions = new SizeF(96, 96);
        AutoScaleMode = AutoScaleMode.Dpi;
        ClientSize = new Size(560, 468);
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        BackColor = Fondo;
        ForeColor = Texto;
        Font = new Font("Segoe UI", 10);
        Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);
        Rotulo("Padghost", 24, 16, 400, 36, new Font("Segoe UI Semibold", 17), Texto);
        Rotulo(T.X("Use your Wii U GamePad with your PC. Checked items will be installed.", "Usa el GamePad de Wii U con tu PC. Se instalará lo que esté marcado."), 24, 52, 512, 24, Font, Suave);

        m_steps.Add(new Paso { Id = "app", Nombre = "Padghost", Nota = T.X("The app.", "La app."), Esta = delegate { return m_copied; } });
        m_steps.Add(new Paso { Id = "virtual", Nombre = T.X("Windows virtualization", "Virtualización de Windows"), Nota = T.X("Already part of Windows, it just gets turned on. Needs a restart.", "Ya viene con Windows, solo se activa. Pide reiniciar."), Esta = Pasos.HayVirtualizacion });
        m_steps.Add(new Paso { Id = "conexion", Nombre = T.X("GamePad connection (Barista)", "Conexión con el mando (Barista)"), Nota = T.X("Downloads about 1 GB. The longest step: about 15 minutes.", "Descarga cerca de 1 GB. Es lo que más tarda: unos 15 minutos."), Esta = Pasos.HayConexion });
        m_steps.Add(new Paso { Id = "mando", Nombre = T.X("Xbox controller (ViGEmBus)", "Mando de Xbox (ViGEmBus)"), Nota = T.X("Optional. To play games with the GamePad buttons.", "Opcional. Para jugar con los botones del GamePad."), Opcional = true, Esta = Pasos.HayMando });
        m_steps.Add(new Paso { Id = "pantalla", Nombre = T.X("Own screen (Virtual Display Driver)", "Pantalla propia (Virtual Display Driver)"), Nota = T.X("Optional. The GamePad becomes an extra monitor, not a copy.", "Opcional. El GamePad es un monitor más, no una copia."), Opcional = true, Esta = Pasos.HayPantalla });
        int y = 92;
        foreach (var s in m_steps)
        {
            s.Casilla = new CheckBox { Text = s.Nombre, Font = new Font("Segoe UI Semibold", 10), ForeColor = Texto, AutoCheck = s.Opcional };
            s.Casilla.SetBounds(26, y, 390, 24);
            Controls.Add(s.Casilla);
            Rotulo(s.Nota, 44, y + 23, 400, 22, new Font("Segoe UI", 9), Suave);
            s.Estado = Rotulo("", 420, y, 116, 24, Font, Suave);
            s.Estado.TextAlign = ContentAlignment.MiddleRight;
            y += 52;
        }
        m_desktop.SetBounds(26, 356, 400, 24);
        m_desktop.Text = T.X("Create a desktop shortcut", "Crear un acceso directo en el escritorio");
        m_desktop.Checked = true;
        m_desktop.ForeColor = Suave;
        Controls.Add(m_desktop);
        m_status.SetBounds(24, 390, 336, 66);
        m_status.ForeColor = Suave;
        m_status.TextAlign = ContentAlignment.MiddleLeft;
        Controls.Add(m_status);
        m_go.SetBounds(372, 400, 164, 44);
        m_go.FlatStyle = FlatStyle.Flat;
        m_go.FlatAppearance.BorderSize = 0;
        m_go.BackColor = Azul;
        m_go.Font = new Font("Segoe UI Semibold", 11);
        m_go.Text = T.X("Install", "Instalar");
        m_language.Text = T.X("Español", "English");
        m_language.SetBounds(436, 18, 100, 24);
        m_language.TextAlign = ContentAlignment.MiddleRight;
        m_language.LinkColor = m_language.ActiveLinkColor = Color.FromArgb(110, 180, 245);
        m_language.LinkBehavior = LinkBehavior.HoverUnderline;
        m_language.LinkClicked += delegate { if (m_busy) return; T.Es = !T.Es; Programa.s_again = true; Close(); };
        Controls.Add(m_language);
        m_language.BringToFront();
        m_go.Click += delegate { Pulsar(); };
        Shown += delegate { if (m_resumed) Instalar(); }; // seguimos tras reiniciar
        Controls.Add(m_go);
        ResumeLayout(false);
        PerformAutoScale();
        Pasos.Avisar = delegate(string t) { if (IsHandleCreated) BeginInvoke((Action)delegate { m_status.ForeColor = Suave; m_status.Text = t; }); };
        foreach (var s in m_steps)
        {
            bool have = s.Esta();
            s.Casilla.Checked = !have;
            if (have) { s.Casilla.AutoCheck = false; Marcar(s, T.X("Installed", "Ya instalado"), Verde); }
        }
    }
    Label Rotulo(string text, int x, int y, int w, int h, Font font, Color color)
    {
        var l = new Label { Text = text, Font = font, ForeColor = color };
        l.SetBounds(x, y, w, h);
        Controls.Add(l);
        return l;
    }
    static void Marcar(Paso s, string text, Color color) { s.Estado.Text = text; s.Estado.ForeColor = color; }
    void Pulsar()
    {
        if (m_busy) { File.WriteAllText(m_cancel, ""); m_go.Enabled = false; m_status.Text = T.X("Cancelling...", "Cancelando..."); return; }
        if (!m_done) { Instalar(); return; }
        if (m_restart) Process.Start(new ProcessStartInfo("shutdown.exe", "/r /t 0") { UseShellExecute = false, CreateNoWindow = true });
        else Process.Start("explorer.exe", "\"" + Path.Combine(Pasos.Destino, "Padghost.exe") + "\""); // por el Explorador: no hereda nada
        Close();
    }
    // Si faltaba reiniciar para la virtualizacion y ya se ha hecho, el problema esta en la BIOS.
    void Instalar()
    {
        if (m_busy) return;
        if (m_resumed && !Pasos.HayVirtualizacion())
        {
            m_status.ForeColor = Rojo;
            m_status.Text = T.X("Virtualization is off in your PC's BIOS (Intel VT-x or AMD SVM). Turn it on and try again.", "Falta activar la virtualización en la BIOS de tu PC (Intel VT-x o AMD SVM). Actívala y prueba otra vez.");
            m_go.Text = T.X("Try again", "Probar otra vez");
            return;
        }
        var todo = m_steps.FindAll(delegate(Paso s) { return s.Casilla.Checked && !s.Esta(); });
        File.Delete(m_cancel);
        m_busy = true;
        m_go.Enabled = m_desktop.AutoCheck = false; // sin Enabled: Windows pinta el texto casi negro
        foreach (var s in m_steps) s.Casilla.AutoCheck = false;
        new Thread(delegate()
        {
            string problem = null, extra = null;
            bool restart = false;
            try
            {
                if (todo.Exists(delegate(Paso s) { return s.Id == "app"; }))
                {
                    Estado("app", T.X("In progress...", "En curso..."), Suave);
                    Pasos.Copiar();
                    Pasos.Registrar(m_desktop.Checked);
                    m_copied = true;
                    Estado("app", T.X("Done", "Listo"), Verde);
                }
                var admin = todo.FindAll(delegate(Paso s) { return s.Id != "app"; }).ConvertAll(delegate(Paso s) { return s.Id; });
                if (admin.Count > 0)
                {
                    Pasos.Avisar(T.X("Windows will ask for permission once.", "Windows te pedirá permiso una vez."));
                    bool end = Ayudante.Pedir((T.Es ? "es," : "") + string.Join(",", admin.ToArray()), m_cancel, "", true, delegate(string kind, string id, string text)
                    {
                        if (kind == "TEXTO") { Pasos.Avisar(text); Cancelable(text.Contains("Linux")); }
                        if (kind == "EMPIEZA") { Estado(id, T.X("In progress...", "En curso..."), Suave); Cancelable(false); }
                        if (kind == "LISTO") Estado(id, id == "conexion" && !Pasos.HayConexion() ? T.X("After restart", "Tras reiniciar") : T.X("Done", "Listo"), Verde);
                        if (kind == "FALLO") { Estado(id, T.X("Not installed", "No instalado"), Rojo); if (id == "virtual" || id == "conexion") problem = text; else extra = text; }
                        if (kind == "FIN") restart = text == "reiniciar";
                    });
                    if (!end) problem = T.X("Setup closed before finishing. Try again.", "La instalación se ha cerrado antes de terminar. Prueba otra vez.");
                }
            }
            catch (Fallo e) { problem = e.Message; }
            catch (Exception e) { problem = T.X("Something went wrong: ", "Algo ha fallado: ") + e.Message; }
            bool pending = problem == null && !Pasos.HayConexion();
            if (pending && !restart) problem = T.X("The GamePad connection is not ready. Try again.", "La conexión con el mando no ha quedado lista. Prueba otra vez.");
            if (problem == null && restart && pending) try { Pasos.SeguirAlReiniciar(); } catch (UnauthorizedAccessException) { }
            BeginInvoke((Action)delegate
            {
                m_busy = false;
                m_go.Enabled = true;
                m_done = problem == null;
                m_restart = restart;
                m_status.ForeColor = problem != null || extra != null ? Rojo : Texto;
                m_status.Text = problem ?? extra ?? (!restart ? T.X("All done.", "Todo listo.") : pending ? T.X("Your PC needs a restart. Setup will continue by itself afterwards.", "Falta reiniciar el PC. Después, la instalación seguirá sola.") : T.X("Done. Restart your PC before opening the app.", "Listo. Reinicia el PC antes de abrir la app."));
                m_go.Text = !m_done ? T.X("Try again", "Probar otra vez") : restart ? T.X("Restart now", "Reiniciar ahora") : T.X("Open", "Abrir");
                if (!m_done) { m_desktop.AutoCheck = true; foreach (var s in m_steps) s.Casilla.AutoCheck = s.Opcional && !s.Esta(); }
            });
        }) { IsBackground = true }.Start();
    }
    void Estado(string id, string text, Color color) { BeginInvoke((Action)delegate { Marcar(m_steps.Find(delegate(Paso s) { return s.Id == id; }), text, color); }); }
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
    public void Captura(string file)
    {
        Show();
        Application.DoEvents();
        using (var b = new Bitmap(Width, Height)) { DrawToBitmap(b, new Rectangle(Point.Empty, Size)); b.Save(file); }
    }
}

static class Programa
{
    // Pruebas: copia y quita la app en una carpeta aparte, sin tocar el registro ni los accesos directos.
    static int Probar(string dir, string url, string hash)
    {
        var log = new StringBuilder();
        int bad = 0;
        Pasos.Prueba = true;
        Action<string, bool> check = delegate(string name, bool ok) { log.AppendLine("  " + name.PadRight(48) + (ok ? "bien" : "MAL")); if (!ok) ++bad; };
        Pasos.Destino = Path.Combine(dir, "Padghost");
        try
        {
            Pasos.Copiar();
            check("copia la app", Pasos.HayApp() && File.Exists(Path.Combine(Pasos.Destino, @"motor\adaptadores.txt")) && File.Exists(Path.Combine(Pasos.Destino, @"pantalla\instalar.ps1")));
            check("no lleva datos de nadie", !Directory.Exists(Path.Combine(Pasos.Destino, "datos")) && Directory.GetFiles(Pasos.Destino, "*.raw", SearchOption.AllDirectories).Length == 0);
            Directory.CreateDirectory(Path.Combine(Pasos.Destino, "datos"));
            File.WriteAllText(Path.Combine(Pasos.Destino, @"datos\emparejamiento.raw"), "x");
            Pasos.Copiar();
            check("al actualizar conserva el emparejamiento", File.Exists(Path.Combine(Pasos.Destino, @"datos\emparejamiento.raw")));
            string file = Pasos.Descargar(url, "prueba.zip", hash);
            check("descarga y comprueba", File.Exists(file));
            Pasos.PonerDriver(file, Path.Combine(Pasos.Destino, "pantalla"));
            check("saca el controlador de la pantalla", File.Exists(Path.Combine(Pasos.Destino, @"pantalla\driver\MttVDD.inf")));
            Pasos.Borrar(Path.GetDirectoryName(file));
            bool refused = false;
            try { Pasos.Descargar(url, "prueba.zip", new string('0', 64)); } catch (Fallo) { refused = true; }
            check("rechaza un archivo distinto", refused);
            refused = false;
            try { Pasos.Descargar(url + "x", "prueba.zip", hash); } catch (Fallo) { refused = true; }
            check("avisa si no se puede descargar", refused);
            T.Es = true;
            check("traduce el progreso de Linux", Pasos.Progreso("BARISTA_PROGRESS {\"stage\":1,\"message\":\"Downloading Ubuntu (296 of 592 MiB)\",\"value\":310642176,\"maximum\":621284352}") == "Descargando Linux (parte 1 de 3): 50 %");
            check("traduce el de los controladores", Pasos.Progreso("BARISTA_PROGRESS {\"stage\":3,\"message\":\"Downloading Linux package 31 of 120\",\"value\":30,\"maximum\":120}") == "Descargando paquetes de Linux (parte 3 de 3): 25 %");
            T.Es = false;
            check("y en ingles", Pasos.Progreso("BARISTA_PROGRESS {\"stage\":3,\"message\":\"Downloading Linux package 31 of 120\",\"value\":30,\"maximum\":120}") == "Downloading Linux packages (part 3 of 3): 25 %");
            File.WriteAllText(Path.Combine(Pasos.Destino, @"motor\mio.txt"), "x");
            Pasos.Quitar(false);
            check("al quitar conserva los datos si se pide", !Pasos.HayApp() && File.Exists(Path.Combine(Pasos.Destino, @"datos\emparejamiento.raw")));
            check("al quitar no borra archivos ajenos", File.Exists(Path.Combine(Pasos.Destino, @"motor\mio.txt")));
            Pasos.Quitar(true);
            check("o los borra si se pide", !Directory.Exists(Path.Combine(Pasos.Destino, "datos")));
        }
        catch (Exception e) { log.AppendLine(e.ToString()); ++bad; }
        log.AppendLine("detecta: Barista=" + Pasos.HayBarista() + " usbipd=" + Pasos.HayUsbipd() + " virtualizacion=" + Pasos.HayVirtualizacion() + " mando=" + Pasos.HayMando() + " pantalla=" + Pasos.HayPantalla());
        log.AppendLine("fallos: " + bad);
        File.WriteAllText(Path.Combine(dir, "resultado.txt"), log.ToString());
        return bad;
    }
    // Prepara de verdad el Linux de Barista en una copia, con el mismo camino que la instalacion.
    static int ProbarLinux(string runtime, string log)
    {
        Pasos.Barista = runtime;
        var o = new StringBuilder();
        string last = "";
        o.AppendLine("antes: Linux=" + Pasos.HayLinux());
        bool end = Ayudante.Pedir("linux", Path.Combine(runtime, "cancelar"), " \"" + runtime + "\"", false, delegate(string kind, string id, string text)
        {
            if (kind + text != last) o.AppendLine("  " + kind + " " + text);
            last = kind + text;
            File.WriteAllText(log, o.ToString());
        });
        o.AppendLine("terminado=" + end + " despues: Linux=" + Pasos.HayLinux());
        File.WriteAllText(log, o.ToString());
        return end && Pasos.HayLinux() ? 0 : 1;
    }
    public static bool s_again;
    [STAThread]
    static int Main(string[] args)
    {
        T.Leer(Path.Combine(Pasos.Destino, "datos"));
        ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        if (args.Length == 4 && args[0] == "--probar") return Probar(args[1], args[2], args[3]);
        if (args.Length == 2 && args[0] == "--captura") { new Ventana(false).Captura(args[1]); return 0; }
        if (args.Length == 3 && args[0] == "--captura") { T.Es = args[2] == "es"; new Ventana(false).Captura(args[1]); return 0; }
        if (args.Length >= 4 && args[0] == "--admin") { if (args.Length == 5) { if (Pasos.EsAdmin()) return 2; Pasos.Barista = args[4]; } return Ayudante.Trabajar(args[1], args[2], args[3]); }
        if (args.Length == 3 && args[0] == "--probar-linux") return ProbarLinux(args[1], args[2]);
        if (args.Length == 1 && args[0] == "--desinstalar")
        {
            Pasos.Destino = Path.GetDirectoryName(Application.ExecutablePath);
            if (!File.Exists(Path.Combine(Pasos.Destino, "Padghost.exe"))) return 1;
            var answer = MessageBox.Show(T.X("Padghost will be removed.\n\nDelete your GamePad's pairing too?\n\nBarista, usbipd-win, ViGEmBus and the virtual screen stay: remove them separately.", "Se quitará Padghost.\n\n¿Quieres borrar también el emparejamiento de tu mando?\n\nBarista, usbipd-win, ViGEmBus y la pantalla virtual no se tocan: se quitan aparte."),
                T.X("Uninstall Padghost", "Desinstalar Padghost"), MessageBoxButtons.YesNoCancel, MessageBoxIcon.Question, MessageBoxDefaultButton.Button2);
            if (answer == DialogResult.Cancel) return 0;
            try { Pasos.Quitar(answer == DialogResult.Yes); Pasos.Olvidar(); }
            catch (Fallo e) { MessageBox.Show(e.Message, "Padghost"); return 1; }
            return 0;
        }
        do { s_again = false; Application.Run(new Ventana(args.Length == 1 && args[0] == "--continuar")); } while (s_again);
        return 0;
    }
}
