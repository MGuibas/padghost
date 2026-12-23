// Padghost: ventana que arranca, vigila y apaga todo lo necesario para usar el GamePad con Windows.
using System;
using System.Collections;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Globalization;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Web.Script.Serialization;
using System.Windows.Forms;
using Json = System.Collections.Generic.Dictionary<string, object>;

[assembly: AssemblyTitle("Padghost")]
[assembly: AssemblyProduct("Padghost")]
[assembly: AssemblyVersion("0.1.0.0")]

class Fallo : Exception { public Fallo(string text) : base(text) { } }
class Cancelado : Exception { }

static class Rutas
{
    public static readonly string App = AppDomain.CurrentDomain.BaseDirectory;
    public static readonly string Motor = Path.Combine(App, "motor");
    public static readonly string Datos = Path.Combine(App, "datos");
    static readonly string Programas = Environment.GetEnvironmentVariable("ProgramW6432") ?? Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
    public static readonly string Barista = Path.Combine(Programas, @"Barista\runtime");
    public static readonly string Usbipd = Path.Combine(Programas, @"usbipd-win\usbipd.exe");
    public static string Dato(string name) { return Path.Combine(Datos, name); }
    // Lee un registro aunque otro programa lo este escribiendo.
    public static string Leer(string name)
    {
        try
        {
            using (var f = new FileStream(Dato(name), FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            using (var r = new StreamReader(f, Encoding.UTF8)) return r.ReadToEnd();
        }
        catch (IOException) { return ""; }
    }
    static readonly object s_lock = new object();
    public static void Anotar(string text)
    {
        lock (s_lock)
            try { File.AppendAllText(Dato("app.log"), DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss ") + text + "\r\n"); }
            catch (IOException) { }
    }
}

static class Win
{
    [StructLayout(LayoutKind.Sequential)] struct Ahorro { public uint Version, Control, State; }
    [DllImport("kernel32.dll")] static extern bool SetProcessInformation(IntPtr process, int kind, ref Ahorro info, int size);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr CreateJobObjectW(IntPtr security, string name);
    [DllImport("kernel32.dll")] static extern bool SetInformationJobObject(IntPtr job, int kind, byte[] info, int size);
    [DllImport("kernel32.dll")] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    static readonly IntPtr s_job = CrearGrupo();
    static IntPtr CrearGrupo()
    {
        IntPtr job = CreateJobObjectW(IntPtr.Zero, null);
        var info = new byte[IntPtr.Size == 8 ? 144 : 112]; // JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        BitConverter.GetBytes(0x2000).CopyTo(info, 16);     // KILL_ON_JOB_CLOSE
        SetInformationJobObject(job, 9, info, info.Length);
        return job;
    }
    // Si esta app se cierra de golpe, Windows cierra tambien el proceso.
    public static void Atar(Process p) { AssignProcessToJobObject(s_job, p.Handle); }
    // Windows baja la precision del reloj en segundo plano y Linux se bloquea al arrancar.
    public static void RelojPreciso(Process p)
    {
        var info = new Ahorro { Version = 1, Control = 1 | 4, State = 0 };
        if (!SetProcessInformation(p.Handle, 4, ref info, 12)) Rutas.Anotar("Aviso: no se ha podido activar el reloj preciso");
    }
}

class Adaptador
{
    public const string Probado = "2001:332a"; // D-Link AX9U
    public string Id, Puerto, Nombre, Controlador;
    public bool Compartido, Ocupado;
    public string Familia { get { return Controlador.StartsWith("rtw89") ? "rtw89" : "otra"; } }
    public override string ToString() { return Nombre + (Id == Probado ? "" : "  (sin probar)"); }

    static Dictionary<string, string> s_known;
    static Dictionary<string, string> Conocidos()
    {
        if (s_known != null) return s_known;
        var known = new Dictionary<string, string>();
        foreach (string line in File.ReadAllLines(Path.Combine(Rutas.Motor, "adaptadores.txt")))
        {
            string[] part = line.Split(' ');
            if (part.Length == 2 && line[0] != '#') known[part[0]] = part[1];
        }
        return s_known = known;
    }
    public static string Usbipd(string args, out int code)
    {
        var info = new ProcessStartInfo(Rutas.Usbipd, args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, StandardOutputEncoding = Encoding.UTF8 };
        using (var p = Process.Start(info))
        {
            string text = p.StandardOutput.ReadToEnd();
            p.WaitForExit();
            code = p.ExitCode;
            return text;
        }
    }
    public static List<Adaptador> Leer(string json)
    {
        var found = new List<Adaptador>();
        var state = new JavaScriptSerializer().Deserialize<Json>(json);
        foreach (Json d in (IEnumerable)state["Devices"])
        {
            var m = System.Text.RegularExpressions.Regex.Match(Convert.ToString(d["InstanceId"]), "VID_([0-9A-F]{4})&PID_([0-9A-F]{4})", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
            string id = (m.Groups[1].Value + ":" + m.Groups[2].Value).ToLowerInvariant(), bus = d["BusId"] as string, driver;
            if (!m.Success || string.IsNullOrEmpty(bus) || !Conocidos().TryGetValue(id, out driver)) continue;
            found.Add(new Adaptador { Id = id, Puerto = bus, Controlador = driver, Compartido = d["PersistedGuid"] != null, Ocupado = d["ClientIPAddress"] != null,
                Nombre = id == Probado ? "D-Link AX9U" : NombreCorto(Convert.ToString(d["Description"]), id) });
        }
        found.Sort(delegate(Adaptador a, Adaptador b) { int c = (b.Id == Probado).CompareTo(a.Id == Probado); return c != 0 ? c : string.CompareOrdinal(a.Puerto, b.Puerto); });
        return found;
    }
    // usbipd junta los nombres de todas las partes del aparato: interesa la del WiFi.
    static string NombreCorto(string text, string id)
    {
        string best = null;
        foreach (string part in text.Split(','))
            if (System.Text.RegularExpressions.Regex.IsMatch(part, "wi-?fi|wireless|wlan|802\\.11|\\bA[CX]\\d", System.Text.RegularExpressions.RegexOptions.IgnoreCase)) { best = part.Trim(); break; }
        if (string.IsNullOrEmpty(best)) best = T.X("WiFi adapter ", "Adaptador WiFi ") + id;
        return best.Length > 44 ? best.Substring(0, 43) + "\u2026" : best;
    }
    public static List<Adaptador> Todos()
    {
        if (!File.Exists(Rutas.Usbipd)) return new List<Adaptador>();
        int code;
        return Leer(Usbipd("state", out code));
    }
    // El elegido en la ventana; si no hay o no esta enchufado, el primero.
    public static Adaptador Elegido()
    {
        var all = Todos();
        string saved = Rutas.Leer("adaptador.txt").Trim();
        foreach (var a in all) if (a.Id == saved) return a;
        return all.Count > 0 ? all[0] : null;
    }
    // Muchos aparecen primero como un lector de CD con su instalador.
    public static bool EnModoCd()
    {
        int code;
        string list = Usbipd("list", out code).ToLowerInvariant();
        return list.Contains("0bda:1a2b") || list.Contains("0e8d:2870");
    }
}

// La maquina virtual de Barista y los dos programas propios que la acompanan.
class Maquina
{
    readonly Func<bool> m_cancel;
    readonly BlockingCollection<string> m_lines = new BlockingCollection<string>();
    Process m_linux, m_bridge, m_screen;
    int m_port;
    string m_key;
    public bool HayCancelacion = true;

    public Maquina(Func<bool> cancel) { m_cancel = cancel; }

    static int PuertoLibre()
    {
        var l = new TcpListener(IPAddress.Loopback, 0);
        l.Start();
        try { return ((IPEndPoint)l.LocalEndpoint).Port; } finally { l.Stop(); }
    }
    static Process Lanzar(string exe, string args, string log, bool keep_output)
    {
        var info = new ProcessStartInfo(exe, args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardInput = true,
            RedirectStandardOutput = true, RedirectStandardError = true, WorkingDirectory = Rutas.Datos };
        return Lanzar(info, log, keep_output);
    }
    static Process Lanzar(ProcessStartInfo info, string log, bool keep_output)
    {
        var file = new StreamWriter(new FileStream(Rutas.Dato(log), FileMode.Create, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete), new UTF8Encoding(false)) { AutoFlush = true };
        var p = new Process { StartInfo = info };
        DataReceivedEventHandler save = delegate(object s, DataReceivedEventArgs e) { if (e.Data != null) lock (file) file.WriteLine(e.Data); };
        p.ErrorDataReceived += save;
        if (keep_output) p.OutputDataReceived += save;
        p.Start();
        p.BeginErrorReadLine();
        if (keep_output) p.BeginOutputReadLine();
        return p;
    }
    static string Q(string s) { return "\"" + s + "\""; }
    static string Coma(string path) { return path.Replace(",", ",,"); }

    public void Arrancar(Adaptador usb_device, string country)
    {
        var recipe = new JavaScriptSerializer().Deserialize<Json>(File.ReadAllText(Path.Combine(Rutas.Barista, @"provision\recipe.json")));
        string disk = Path.Combine(Rutas.Barista, "guest-" + recipe["backendId"] + ".qcow2"), state = Rutas.Dato("emparejamiento.raw");
        if (!File.Exists(state)) using (var f = File.Create(state)) f.SetLength(64 * 1024 * 1024);

        int usb = PuertoLibre();
        File.WriteAllText(Rutas.Dato("limite.txt"), "0 0"); // sin limite de velocidad
        File.Delete(Rutas.Dato("usb.log"));
        m_bridge = Lanzar(Path.Combine(Rutas.Motor, "UsbPuente.exe"), usb + " " + Q(Rutas.Dato("limite.txt")) + " " + usb_device.Controlador, "usb.log", true);
        Win.Atar(m_bridge);
        for (int i = 0; i < 50 && !Rutas.Leer("usb.log").Contains("listo"); ++i) Thread.Sleep(100);
        do m_port = PuertoLibre(); while (m_port == usb);
        var random = new byte[32];
        using (var r = RandomNumberGenerator.Create()) r.GetBytes(random);
        m_key = BitConverter.ToString(random).Replace("-", "").ToLowerInvariant(); // de un solo uso

        // Ajustes de Linux solo en memoria: el disco de Barista se abre con snapshot y no cambia.
        string script = File.ReadAllText(Path.Combine(Rutas.Motor, "diagnostico.sh")).Replace("\r\n", "\n")
            .Replace("@RELOJ@", Convert.ToBase64String(File.ReadAllBytes(Path.Combine(Rutas.Motor, "reloj.py")))).Replace("@ESPERA@", Convert.ToBase64String(File.ReadAllBytes(Path.Combine(Rutas.Motor, "espera.i420.gz")))).Replace("@PAIS@", country).Replace("@FAMILIA@", usb_device.Familia);
        File.WriteAllText(Rutas.Dato("arranque.conf"), "f+~ /opt/barista-test/dispatch.sh 0644 root root - " +
            Convert.ToBase64String(new UTF8Encoding(false).GetBytes(script)) + "\n", new UTF8Encoding(false));

        var a = new List<string> { "-L", Path.Combine(Rutas.Barista, @"qemu\share"), "-accel", "whpx", "-m", "3072", "-smp", "3",
            "-display", "none", "-no-reboot", "-monitor", "none", "-nic", "none",
            "-serial", "file:" + Rutas.Dato("linux-kernel.log"), "-serial", "file:" + Rutas.Dato("linux-servicio.log"),
            "-drive", "if=none,id=os,format=qcow2,snapshot=on,file=" + Coma(disk), "-device", "virtio-blk-pci,drive=os,bootindex=1",
            "-drive", "if=none,id=state,format=raw,file=" + Coma(state), "-device", "virtio-blk-pci,drive=state,serial=barista-state",
            "-fw_cfg", "name=opt/barista/control,string=1", "-chardev", "stdio,id=control,signal=off", "-device", "virtio-serial-pci",
            "-device", "virtserialport,chardev=control,name=org.barista.control.1",
            "-fw_cfg", "name=opt/io.systemd.credentials/tmpfiles.extra,file=" + Coma(Rutas.Dato("arranque.conf")),
            "-fw_cfg", "name=opt/barista/busid,string=" + usb_device.Puerto,
            "-chardev", "socket,id=usb,host=127.0.0.1,port=" + usb + ",nodelay=on", "-device", "virtserialport,chardev=usb,name=org.barista.usb.1",
            "-fw_cfg", "name=opt/barista/media-token,string=" + m_key,
            "-chardev", "socket,id=media,host=127.0.0.1,port=" + m_port + ",server=on,wait=off,nodelay=on",
            "-device", "virtserialport,chardev=media,name=org.barista.media.1" };
        foreach (string log in new[] { "linux-kernel", "linux-servicio" })
            if (File.Exists(Rutas.Dato(log + ".log")))
            {   // se guarda el del intento anterior: si falla, ahi esta el motivo
                File.Copy(Rutas.Dato(log + ".log"), Rutas.Dato(log + "-anterior.log"), true);
                File.Delete(Rutas.Dato(log + ".log"));
            }
        m_linux = Lanzar(Path.Combine(Rutas.Barista, @"qemu\qemu-system-x86_64.exe"), string.Join(" ", a.ConvertAll(Q).ToArray()), "qemu.log", false);
        Win.Atar(m_linux);
        Win.RelojPreciso(m_linux);
        var output = m_linux.StandardOutput;
        new Thread(delegate()
        {
            try { string line; while ((line = output.ReadLine()) != null) m_lines.Add(line); } catch (IOException) { }
            m_lines.CompleteAdding();
        }) { IsBackground = true }.Start();
    }
    // false: Linux se ha bloqueado al arrancar (pasa a veces) y hay que repetir.
    public bool EsperarArranque()
    {
        var limit = Stopwatch.StartNew();
        while (limit.Elapsed.TotalSeconds < 90)
        {
            var m = Recibir(1, null, false);
            if (m != null) return Verdad(m, "ready");
            if (Rutas.Leer("linux-kernel.log").Contains("Kernel panic")) return false;
        }
        return false;
    }
    Json Recibir(double seconds, string id, bool must)
    {
        var limit = Stopwatch.StartNew();
        while (limit.Elapsed.TotalSeconds < seconds)
        {
            if (HayCancelacion && m_cancel()) throw new Cancelado();
            string line;
            if (!m_lines.TryTake(out line, 200))
            {
                if (m_lines.IsCompleted) throw new Fallo(T.X("The virtual machine closed.\n", "La máquina virtual se ha cerrado.\n") + Rutas.Leer("qemu.log").Trim());
                continue;
            }
            Json m;
            try { m = new JavaScriptSerializer().Deserialize<Json>(line); }
            catch (ArgumentException) { continue; }
            catch (InvalidOperationException) { continue; }
            if (m != null && (id == null || Texto(m, "id") == id)) return m;
        }
        if (must) throw new Fallo(T.X("Linux did not answer in time.", "Linux no ha respondido a tiempo."));
        return null;
    }
    public object Pedir(string method, double seconds, Json extra)
    {
        string id = Guid.NewGuid().ToString("N");
        var m = new Json { { "version", 1 }, { "id", id }, { "method", method } };
        if (extra != null) foreach (var e in extra) m[e.Key] = e.Value;
        var bytes = new UTF8Encoding(false).GetBytes(new JavaScriptSerializer().Serialize(m) + "\n");
        m_linux.StandardInput.BaseStream.Write(bytes, 0, bytes.Length);
        m_linux.StandardInput.BaseStream.Flush();
        var reply = Recibir(seconds, id, true);
        if (!Verdad(reply, "ok")) throw new Fallo(method + ": " + Texto(reply, "error"));
        return reply.ContainsKey("result") ? reply["result"] : null;
    }
    public static string Texto(Json m, string key) { return m.ContainsKey(key) && m[key] != null ? Convert.ToString(m[key], CultureInfo.InvariantCulture) : ""; }
    public static bool Verdad(Json m, string key) { return m.ContainsKey(key) && m[key] is bool && (bool)m[key]; }

    // Abre (o reabre) el programa que lleva Windows al mando.
    public void Pantalla()
    {
        if (m_screen != null && !m_screen.HasExited) return;
        if (m_screen != null) Rutas.Anotar("PadghostEngine se ha cerrado (" + m_screen.ExitCode + "): se abre otra vez");
        var info = new ProcessStartInfo(Path.Combine(Rutas.Motor, "PadghostEngine.exe")) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardInput = true,
            RedirectStandardOutput = true, RedirectStandardError = true, WorkingDirectory = Rutas.Datos };
        info.EnvironmentVariables["PADGHOST_PUERTO"] = m_port.ToString();
        info.EnvironmentVariables["PADGHOST_CLAVE"] = m_key;
        info.EnvironmentVariables["PADGHOST_HOME"] = Control_.HomeLibre ? "1" : "0";
        m_screen = Lanzar(info, "engine.log", true);
    }
    static void Matar(Process p)
    {
        try { if (p != null && !p.HasExited) { p.Kill(); p.WaitForExit(5000); } }
        catch (InvalidOperationException) { }
        catch (System.ComponentModel.Win32Exception) { }
    }
    public void Cerrar(bool clean)
    {
        HayCancelacion = false;
        if (m_screen != null && !m_screen.HasExited)
        {   // al cerrarse la tuberia, PadghostEngine deja los monitores como estaban y termina
            m_screen.StandardInput.Close();
            m_screen.WaitForExit(6000);
        }
        Matar(m_screen);
        if (clean && m_linux != null && !m_linux.HasExited)
            try { Pedir("Shutdown", 45, null); m_linux.WaitForExit(20000); }
            catch (Fallo) { }
            catch (IOException) { }
        Matar(m_linux);
        Matar(m_bridge);
    }
}

enum Fase { Apagado, Encendiendo, Esperando, Emparejar, Conectado, Apagando, Error, Reenchufar }

// Guia para quitar y volver a poner el adaptador. Al apagarse Linux, el adaptador desaparece de Windows
// un momento sin que nadie lo toque: eso no cuenta como desenchufarlo.
class Reenchufe
{
    public const int Quitar = 0, Contar = 1, Poner = 2, Listo = 3;
    public int Paso;
    public int Quedan = 3;        // segundos que faltan para volver a ponerlo
    double m_here = -1, m_away = -1;
    bool m_seen;
    public int Mirar(bool here, double t)
    {
        if (here) { m_away = -1; if (m_here < 0) m_here = t; } else { m_here = -1; if (m_away < 0) m_away = t; }
        if (Paso == Quitar)
        {
            if (here) m_seen = m_seen || t - m_here >= 2;
            else if (t - m_away >= (m_seen ? 0.8 : 6)) Paso = Contar; // sin haberlo visto quieto, puede ser solo el apagado
        }
        if (Paso == Contar && !here)
        {
            Quedan = Math.Max(1, (int)Math.Ceiling(3 - (t - m_away)));
            if (t - m_away >= 3) Paso = Poner;
        }
        if ((Paso == Contar || Paso == Poner) && here && t - m_here >= 1) Paso = Listo;
        return Paso;
    }
}

class Control_
{
    public Reenchufe Guia = new Reenchufe();
    int m_stuck;                  // bloqueos seguidos del adaptador
    public Fase Fase = Fase.Apagado;
    public string Detalle = "";
    public int[] Codigo;          // simbolos que hay que tocar al emparejar
    public int Paso;              // 0-100 mientras enciende
    public bool ApagarSolo = true;
    public volatile bool Repetir; // si falla al emparejar, 'Probar otra vez' vuelve a emparejar
    string m_used;                // adaptador usado la ultima vez
    public event Action Cambio;
    Thread m_thread;
    protected volatile bool m_stop;
    bool m_again;                 // al apagarse, vuelve a encender para emparejar
    readonly object m_turn = new object();
    static readonly double s_wait = Espera();
    static double Espera()
    {
        double v;
        return double.TryParse(Environment.GetEnvironmentVariable("PADGHOST_MINUTOS"), NumberStyles.Float, CultureInfo.InvariantCulture, out v) ? v : 5;
    }

    public bool Activo { get { return m_thread != null && m_thread.IsAlive; } }
    public static bool Emparejado { get { return File.Exists(Rutas.Dato("emparejamiento.raw")); } }

    void Poner(Fase fase, string detail, int step)
    {
        if (fase != Fase || detail != Detalle) Rutas.Anotar(fase + ": " + detail.Replace("\n", " "));
        Fase = fase;
        Detalle = detail;
        Paso = step;
        if (Cambio != null) Cambio();
    }
    public void Encender(bool pair)
    {
        if (Activo) return;
        m_stop = m_again = false;
        m_stuck = 0;
        Codigo = null;
        m_thread = new Thread(delegate() { Trabajar(pair); }) { IsBackground = true };
        m_thread.Start();
    }
    public void Apagar() { lock (m_turn) { m_again = false; m_stop = true; } }
    // Con todo encendido: apaga limpio y vuelve a encender en modo emparejar (otro mando o el mismo).
    public void Reemparejar() { lock (m_turn) if (Activo && !m_stop) m_again = m_stop = true; }
    public bool Esperar(int ms) { return m_thread == null || m_thread.Join(ms); }

    static string Falta()
    {
        if (!Directory.Exists(Rutas.Barista)) return T.X("The GamePad connection (Barista) is missing. Open the installer to add it.", "Falta la conexión con el mando (Barista). Abre Padghost Setup para añadirla.");
        if (!File.Exists(Rutas.Usbipd)) return T.X("usbipd-win is missing. Open the installer to add it.", "Falta usbipd-win. Abre Padghost Setup para añadirlo.");
        if (Directory.GetFiles(Rutas.Barista, "guest-*.qcow2").Length == 0) return T.X("The setup is not finished. Open the installer to complete it.", "Falta preparar el Linux de Barista. Abre Padghost Setup para terminar.");
        foreach (string f in new[] { "PadghostEngine.exe", "UsbPuente.exe", "diagnostico.sh", "reloj.py", "espera.i420.gz", "adaptadores.txt" })
            if (!File.Exists(Path.Combine(Rutas.Motor, f))) return T.X("Missing file motor\\" + f + ". Download the full app again.", "Falta el archivo motor\\" + f + ". Vuelve a descargar la app completa.");
        return null;
    }
    static string Pais()
    {
        try { return RegionInfo.CurrentRegion.TwoLetterISORegionName; } catch (ArgumentException) { return "ES"; }
    }
    static void Compartir(string bus)
    {   // solo la primera vez: Windows pide permiso de administrador
        try
        {
            using (var p = Process.Start(new ProcessStartInfo(Rutas.Usbipd, "bind --busid " + bus) { Verb = "runas", UseShellExecute = true, WindowStyle = ProcessWindowStyle.Hidden }))
                if (p != null) p.WaitForExit(60000);
        }
        catch (System.ComponentModel.Win32Exception) { throw new Fallo(T.X("Administrator permission is needed the first time, to use the adapter.", "Hace falta tu permiso de administrador la primera vez, para poder usar el adaptador.")); }
        var a = Adaptador.Todos().Find(delegate(Adaptador x) { return x.Puerto == bus; });
        if (a == null || !a.Compartido) throw new Fallo(T.X("The adapter could not be prepared.", "No se ha podido preparar el adaptador."));
    }

    // El chip se ha bloqueado: solo se arregla quitandole la corriente.
    class Atascado : Fallo { public Atascado(string text) : base(text) { } }
    public static string Reenchufa { get { return T.X("It got stuck, and only cutting its power fixes it. Take it out of the USB port: I'll tell you when to put it back.", "Se ha bloqueado y solo se arregla quitándole la corriente. Sácalo del USB: te aviso cuando haya que ponerlo."); } }
    public static string ReenchufaOtra { get { return T.X("It's still stuck. Take it out again and, this time, put it in another USB port.", "Sigue bloqueado. Sácalo otra vez y, ahora, ponlo en otro puerto USB."); } }
    public static string ReenchufaYa { get { return T.X("Your GamePad is already paired. Only the adapter got stuck: take it out of the USB port and I'll tell you when to put it back.", "Tu mando ya está emparejado. Solo se ha bloqueado el adaptador: sácalo del USB y te aviso cuando haya que ponerlo."); } }
    public static string TextoGuia(int step, string first)
    {
        return step == Reenchufe.Quitar ? first : step == Reenchufe.Contar ? T.X("Good. Don't plug it in yet.", "Bien. No lo enchufes todavía.")
            : step == Reenchufe.Poner ? T.X("Put it back in the USB port.", "Vuelve a ponerlo en el USB.") : T.X("Leave it plugged in. I'll continue by myself.", "Déjalo puesto. Yo sigo solo.");
    }

    // Espera a que se desenchufe y se vuelva a enchufar. false si se cancela.
    bool EsperarReenchufe(string text)
    {
        var guide = new Reenchufe();
        Guia = guide;
        for (var t = Stopwatch.StartNew(); !m_stop; Thread.Sleep(300))
        {
            bool here = Adaptador.Todos().Exists(delegate(Adaptador a) { return a.Id == m_used; });
            int step = guide.Mirar(here, t.Elapsed.TotalSeconds);
            Poner(Fase.Reenchufar, TextoGuia(step, text), 5);
            if (step == Reenchufe.Listo) { for (int i = 0; i < 30 && !m_stop; ++i) Thread.Sleep(100); return !m_stop; } // Windows acaba de reconocerlo
        }
        return false;
    }
    // HOME solo queda libre si se ha podido cambiar en Barista (ver diagnostico.sh).
    public static bool HomeLibre { get { return Rutas.Leer("linux-servicio.log").Contains("HOME propio"); } }
    public static string ComoMenu { get { return HomeLibre ? T.X("Press HOME on the GamePad to open the menu.", "Pulsa HOME en el mando para abrir el menú.") : T.X("On the GamePad, press + and − together to open the menu.", "En el mando, pulsa + y − a la vez para abrir el menú."); } }
    public static string Simbolos { get { return T.X("Press the red SYNC button on the back, then tap these symbols in order. If the GamePad says it couldn't connect, just wait 10 seconds.", "Pulsa el botón rojo SYNC de detrás y toca estos símbolos en orden. Si el mando dice que no se ha conectado, espera 10 segundos."); } }
    // Tras emparejar, el mando dice que ha fallado y a los pocos segundos conecta solo.
    public static string Tranquilo { get { return T.X("Paired! The GamePad may say it couldn't connect. Don't touch it: it connects by itself in about 10 seconds.", "¡Emparejado! El mando puede decir que no se ha conectado. No toques nada: conecta solo en unos 10 segundos."); } }
    // Al apagar, el adaptador tarda unos segundos en volver a Windows: se espera a ese mismo, no a otro.
    protected static Adaptador EsperarAdaptador(Func<Adaptador> find, string id, double seconds, Func<bool> stop)
    {
        for (var t = Stopwatch.StartNew(); ; Thread.Sleep(400))
        {
            var a = find();
            if (a != null && !a.Ocupado && (id == null || a.Id == id) || stop() || t.Elapsed.TotalSeconds >= seconds) return a;
        }
    }
    void Trabajar(bool pair)
    {
        for (;;)
        {
            while (Intento(ref pair)) { }
            Repetir = pair;
            lock (m_turn)
            {
                if (!m_again) return;
                m_again = m_stop = false;
            }
            pair = true;
        }
    }
    // true: hay que volver a empezar.
    protected virtual bool Intento(ref bool pair)
    {
        string blocked = null;
        Maquina m = null;
        string error = null, end = "";
        bool clean = true, saved = false, paired = false;
        try
        {
            Poner(Fase.Encendiendo, T.X("Looking for the WiFi adapter...", "Buscando el adaptador WiFi..."), 5);
            string missing = Falta();
            if (missing != null) throw new Fallo(missing);
            var usb = EsperarAdaptador(Adaptador.Elegido, m_used, m_used == null ? 0 : 20, delegate { return m_stop; });
            if (m_stop) throw new Cancelado();
            if (usb == null)
                throw new Fallo(Adaptador.EnModoCd() ? T.X("The adapter is in CD mode. Eject its CD drive in File Explorer and try again.", "El adaptador está en modo CD. Expulsa su unidad de CD en el Explorador de archivos y prueba otra vez.")
                    : T.X("No compatible USB WiFi adapter found. Check that it is plugged in.", "No encuentro ningún adaptador WiFi USB compatible. Comprueba que está enchufado."));
            if (usb.Ocupado) throw new Fallo(T.X("Another program is using the adapter. Close Barista and try again.", "Otro programa está usando el adaptador. Cierra Barista y prueba otra vez."));
            if (!usb.Compartido) Compartir(usb.Puerto);
            m_used = usb.Id;
            string country = Pais(), state = Rutas.Dato("emparejamiento.raw");
            if (pair && File.Exists(state)) { File.Copy(state, Rutas.Dato("emparejamiento-anterior.raw"), true); saved = true; }
            bool ready = false;
            for (int i = 0; i < 4 && !ready; ++i)
            {
                Poner(Fase.Encendiendo, T.X("Starting up...", "Arrancando el sistema del mando..."), 15);
                m = new Maquina(delegate { return m_stop; });
                m.Arrancar(usb, country);
                ready = m.EsperarArranque();
                if (!ready) { m.Cerrar(false); m = null; }
            }
            if (!ready) throw new Fallo(T.X("The system could not start. Try again in a moment.", "El sistema del mando no arranca. Prueba otra vez en un momento."));
            Poner(Fase.Encendiendo, T.X("Connecting the WiFi adapter...", "Conectando el adaptador..."), 35);
            IList radios;
            try { radios = m.Pedir("ListAdapters", 160, null) as IList; }
            catch (Fallo e)
            {
                if (e.Message.Contains("did not create a wireless interface")) throw new Atascado(Reenchufa);
                throw;
            }
            if (radios == null || radios.Count == 0) throw new Atascado(Reenchufa);
            string radio = Maquina.Texto((Json)radios[0], "usbId");
            Rutas.Anotar("Adaptador " + usb.Id + " (" + usb.Controlador + "), crea redes: " + Maquina.Verdad((Json)radios[0], "ap"));
            if (!Maquina.Verdad((Json)radios[0], "ap")) throw new Fallo(T.X("This adapter can't create WiFi networks, so it won't work with the GamePad.", "Este adaptador no puede crear redes WiFi, así que no sirve para el GamePad."));
            Poner(Fase.Encendiendo, T.X("Turning on the antenna...", "Encendiendo la antena..."), 50);
            for (var t = Stopwatch.StartNew(); !Rutas.Leer("linux-servicio.log").Contains("ANTENA LISTA"); Thread.Sleep(500))
            {
                if (m_stop) throw new Cancelado();
                if (Rutas.Leer("linux-servicio.log").Contains("ANTENA SIN5GHZ")) throw new Fallo(T.X("This adapter only supports 2.4 GHz WiFi, and the GamePad needs 5 GHz.", "Este adaptador solo usa WiFi de 2,4 GHz y el GamePad necesita 5 GHz."));
                if (t.Elapsed.TotalSeconds > 150) throw new Atascado(Reenchufa);
            }
            Poner(Fase.Encendiendo, T.X("Creating the GamePad network...", "Creando la red del mando..."), 75);
            pair = pair || Maquina.Verdad((Json)m.Pedir("GetStatus", 40, null), "needsPairing");
            int[] code = null;
            if (pair)
            {
                code = new int[4];
                var b = new byte[4];
                using (var r = RandomNumberGenerator.Create()) r.GetBytes(b);
                for (int i = 0; i < 4; ++i) code[i] = b[i] & 3;
                m.Pedir("Pair", 150, new Json { { "country", country }, { "usbId", radio }, { "code", string.Concat(code) } });
            }
            else m.Pedir("Start", 150, new Json { { "country", country }, { "usbId", radio } });

            bool symbols = false;
            Stopwatch done = null; // desde que se han tocado los simbolos
            var off = Stopwatch.StartNew();
            while (!m_stop)
            {
                var s = (Json)m.Pedir("GetStatus", 40, null);
                string phase = Maquina.Texto(s, "phase"), problem = Maquina.Texto(s, "error");
                if (problem != "" || phase == "failed")
                {
                    if (Maquina.Texto(s, "errorCode") != "AP_START_FAILED") throw new Fallo((problem == "" ? T.X("The connection failed", "La conexión ha fallado") : problem) + " (" + Maquina.Texto(s, "errorCode") + ")");
                    if (!symbols) throw new Atascado(Reenchufa);
                    paired = true;
                    pair = false; // las claves ya estan guardadas: solo falta encender la red normal
                    throw new Atascado(ReenchufaYa);
                }
                if (phase == "runtime" || phase == "pairing") m_stuck = 0; // la antena funciona
                if (symbols && done == null && phase != "pairing") done = Stopwatch.StartNew();
                bool just = done != null && done.Elapsed.TotalSeconds < 30;
                if (Maquina.Verdad(s, "connected"))
                {
                    m.Pantalla();
                    paired = true;
                    pair = false;
                    off.Restart();
                    Codigo = null;
                    Poner(Fase.Conectado, just ? Tranquilo : Control_.ComoMenu, 100);
                }
                else if (phase == "pairing")
                {
                    off.Restart();
                    Codigo = code;
                    symbols = code != null;
                    Poner(Fase.Emparejar, Simbolos, 100);
                }
                else
                {
                    if (phase != "runtime") off.Restart(); else if (symbols) { paired = true; pair = false; }
                    Codigo = null;
                    if (ApagarSolo && off.Elapsed.TotalMinutes >= s_wait) { end = T.X("It turned itself off because the GamePad was off for a while.", "Se ha apagado solo porque el mando llevaba un rato apagado."); break; }
                    if (phase == "runtime" && just) Poner(Fase.Emparejar, Tranquilo, 100);
                    else if (phase == "runtime") Poner(Fase.Esperando, off.Elapsed.TotalSeconds < 45
                        ? T.X("Press its POWER button once and wait a few seconds.", "Pulsa una vez su botón POWER y espera unos segundos.")
                        : T.X("Not connecting? Turn the GamePad off, wait 5 seconds and turn it on again.", "¿No conecta? Apaga el mando, espera 5 segundos y enciéndelo otra vez."), 100);
                    else Poner(Fase.Encendiendo, T.X("Creating the GamePad network...", "Creando la red del mando..."), 85);
                }
                for (int i = 0; i < 10 && !m_stop; ++i) Thread.Sleep(100);
            }
        }
        catch (Cancelado) { }
        catch (Atascado e) { blocked = e.Message; }
        catch (Fallo e) { error = e.Message; }
        catch (Exception e) { error = T.X("Something went wrong: ", "Algo ha fallado: ") + e.Message; Rutas.Anotar(e.ToString()); }
        Codigo = null;
        if (m != null)
        {
            Poner(Fase.Apagando, T.X("Putting your PC back as it was...", "Dejando tu PC como estaba..."), 0);
            try { m.Cerrar(clean); } catch (Exception e) { Rutas.Anotar(e.ToString()); }
        }
        if (saved && !paired) Recuperar();
        if (blocked != null && EsperarReenchufe(++m_stuck > 1 && blocked == Reenchufa ? ReenchufaOtra : blocked)) return true;
        if (error != null) Poner(Fase.Error, error, 0); else if (!m_again) Poner(Fase.Apagado, end, 0);
        return false;
    }
    // Se ha cancelado o ha fallado antes de emparejar: sigue valiendo el mando de antes.
    protected static void Recuperar()
    {
        try { File.Copy(Rutas.Dato("emparejamiento-anterior.raw"), Rutas.Dato("emparejamiento.raw"), true); Rutas.Anotar("Se conserva el mando anterior"); }
        catch (IOException e) { Rutas.Anotar(e.Message); }
    }
}

class Ventana : Form
{
    static readonly Color Fondo = Color.FromArgb(20, 24, 32), Panel = Color.FromArgb(32, 38, 50), Texto = Color.White,
        Rojo = Color.FromArgb(255, 120, 105), Verde = Color.FromArgb(90, 215, 135), Suave = Color.FromArgb(178, 187, 204), Azul = Color.FromArgb(0, 120, 215);
    readonly Control_ m_control;
    readonly Label m_title = new Label(), m_detail = new Label();
    readonly Button m_main = new Button();
    readonly LinkLabel m_pair = new LinkLabel(), m_logs = new LinkLabel(), m_language = new LinkLabel();
    readonly ToolStripMenuItem m_tray_open = new ToolStripMenuItem(), m_tray_exit = new ToolStripMenuItem();
    readonly CheckBox m_auto = new CheckBox();
    readonly NotifyIcon m_tray = new NotifyIcon();
    readonly ToolStripMenuItem m_tray_main = new ToolStripMenuItem();
    readonly ComboBox m_usb = new ComboBox();
    bool m_exit, m_told, m_filling;
    int m_searching;
    Fase m_last = Fase.Apagado;
    int m_step = -1;              // ultimo paso avisado al reenchufar

    public Ventana(Control_ control)
    {
        m_control = control;
        Text = "Padghost";
        SuspendLayout();
        AutoScaleDimensions = new SizeF(96, 96);
        AutoScaleMode = AutoScaleMode.Dpi;
        ClientSize = new Size(520, 440);
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        BackColor = Fondo;
        ForeColor = Texto;
        Font = new Font("Segoe UI", 10);
        DoubleBuffered = true;
        Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);

        m_title.SetBounds(20, 128, 480, 38);
        m_title.Font = new Font("Segoe UI Semibold", 17);
        m_title.TextAlign = ContentAlignment.MiddleCenter;
        m_detail.SetBounds(30, 168, 460, 62);
        m_detail.ForeColor = Suave;
        m_detail.TextAlign = ContentAlignment.TopCenter;
        m_main.SetBounds(150, 262, 220, 46);
        m_main.FlatStyle = FlatStyle.Flat;
        m_main.FlatAppearance.BorderSize = 0;
        m_main.ForeColor = Texto;
        m_main.Font = new Font("Segoe UI Semibold", 11);
        m_main.Click += delegate { Alternar(); };
        m_auto.SetBounds(24, 368, 480, 26);
        m_auto.ForeColor = Suave;
        m_auto.Checked = !File.Exists(Rutas.Dato("no-apagar-solo"));
        m_control.ApagarSolo = m_auto.Checked;
        m_auto.CheckedChanged += delegate
        {
            m_control.ApagarSolo = m_auto.Checked;
            if (m_auto.Checked) File.Delete(Rutas.Dato("no-apagar-solo")); else File.WriteAllText(Rutas.Dato("no-apagar-solo"), "");
        };
        m_usb.SetBounds(110, 326, 300, 28);
        m_usb.DropDownStyle = ComboBoxStyle.DropDownList;
        m_usb.FlatStyle = FlatStyle.Flat;
        m_usb.BackColor = Panel;
        m_usb.ForeColor = Texto;
        m_usb.DrawMode = DrawMode.OwnerDrawFixed;
        m_usb.DrawItem += delegate(object o, DrawItemEventArgs e)
        {
            using (var b = new SolidBrush((e.State & DrawItemState.Selected) != 0 && m_usb.DroppedDown ? Azul : Panel)) e.Graphics.FillRectangle(b, e.Bounds);
            if (e.Index >= 0) TextRenderer.DrawText(e.Graphics, m_usb.Items[e.Index].ToString(), m_usb.Font, e.Bounds, m_usb.Enabled ? Texto : Suave, TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis);
        };
        m_usb.SelectedIndexChanged += delegate
        {
            var a = m_usb.SelectedItem as Adaptador;
            if (!m_filling && a != null) File.WriteAllText(Rutas.Dato("adaptador.txt"), a.Id);
        };
        Enlace(m_pair, 24, delegate { if (m_control.Fase == Fase.Emparejar) m_control.Apagar(); else Emparejar(); });
        Enlace(m_logs, 380, delegate { Process.Start("explorer.exe", "\"" + Rutas.Datos + "\""); });
        Enlace(m_language, 380, delegate { T.Es = !T.Es; T.Guardar(Rutas.Datos); Traducir(); });
        m_language.Top = 6;
        m_language.TextAlign = ContentAlignment.MiddleRight;
        m_pair.TextAlign = ContentAlignment.MiddleLeft;
        m_logs.TextAlign = ContentAlignment.MiddleRight;
        Controls.AddRange(new Control[] { m_title, m_detail, m_main, m_usb, m_auto, m_pair, m_logs, m_language });
        ResumeLayout(false);
        PerformAutoScale();

        var menu = new ContextMenuStrip();
        m_tray_open.Click += delegate { Mostrar(); };
        menu.Items.Add(m_tray_open);
        m_tray_main.Click += delegate { Alternar(); };
        menu.Items.Add(m_tray_main);
        m_tray_exit.Click += delegate { Salir(); };
        menu.Items.Add(m_tray_exit);
        m_tray.Icon = Icon;
        m_tray.Text = "Padghost";
        m_tray.ContextMenuStrip = menu;
        m_tray.DoubleClick += delegate { Mostrar(); };
        m_control.Cambio += delegate { if (IsHandleCreated && !IsDisposed) try { BeginInvoke((Action)Pintar); } catch (InvalidOperationException) { } };
        // El idioma tambien se cambia desde el menu del GamePad.
        var watch = new System.Windows.Forms.Timer { Interval = 1000 };
        watch.Tick += delegate { if (T.Leer(Rutas.Datos)) Traducir(); };
        watch.Start();
        Traducir();
    }
    void Traducir()
    {
        m_auto.Text = T.X("Turn everything off if the GamePad is off for 5 minutes", "Apagarlo todo si el mando lleva 5 minutos apagado");
        m_logs.Text = T.X("Open logs", "Abrir registros");
        m_language.Text = T.X("Español", "English");
        m_tray_open.Text = T.X("Open", "Abrir");
        m_tray_exit.Text = T.X("Exit", "Salir");
        Pintar();
    }
    void Enlace(LinkLabel l, int x, Action click)
    {
        l.SetBounds(x, 400, x > 200 ? 116 : 250, 24);
        l.LinkColor = l.ActiveLinkColor = Color.FromArgb(110, 180, 245);
        l.LinkBehavior = LinkBehavior.HoverUnderline;
        l.LinkClicked += delegate { click(); };
    }
    // Busca adaptadores sin parar la ventana; tambien al enchufar o quitar un USB.
    public void Buscar()
    {
        int turn = ++m_searching;
        new Thread(delegate()
        {
            Thread.Sleep(turn == 1 ? 0 : 700);
            if (turn != m_searching) return;
            List<Adaptador> all;
            try { all = Adaptador.Todos(); } catch (Exception e) { Rutas.Anotar(e.Message); return; }
            string saved = Rutas.Leer("adaptador.txt").Trim();
            try { BeginInvoke((Action)delegate { Rellenar(all, saved); }); } catch (InvalidOperationException) { }
        }) { IsBackground = true }.Start();
    }
    void Rellenar(List<Adaptador> all, string saved)
    {
        m_filling = true;
        m_usb.Items.Clear();
        foreach (var a in all) m_usb.Items.Add(a);
        if (all.Count == 0) m_usb.Items.Add(T.X("No compatible adapter", "Ningún adaptador compatible"));
        int i = all.FindIndex(delegate(Adaptador a) { return a.Id == saved; });
        m_usb.SelectedIndex = Math.Max(0, i);
        m_filling = false;
    }
    protected override void WndProc(ref Message m)
    {
        base.WndProc(ref m);
        if (m.Msg == 0x219 && m_searching > 0) Buscar(); // WM_DEVICECHANGE
    }
    // Un adaptador nuevo que no hemos probado: se avisa una vez.
    bool Aceptar()
    {
        var a = m_usb.SelectedItem as Adaptador;
        if (a == null || a.Id == Adaptador.Probado || Rutas.Leer("aceptados.txt").Contains(a.Id)) return true;
        if (MessageBox.Show(this, a.Nombre + T.X(" should work, but it hasn't been tested yet.\n\nWhile the GamePad uses it, Windows can't use it for internet.\n\nContinue?", " debería funcionar, pero todavía no lo hemos probado.\n\nMientras lo uses con el GamePad, Windows no podrá usarlo para internet.\n\n¿Quieres seguir?"),
            "Padghost", MessageBoxButtons.YesNo, MessageBoxIcon.Information) != DialogResult.Yes) return false;
        File.AppendAllText(Rutas.Dato("aceptados.txt"), a.Id + "\n");
        return true;
    }
    public void Bandeja() { m_tray.Visible = true; }
    void Alternar()
    {
        if (m_control.Fase == Fase.Apagando) return;
        if (m_control.Activo) m_control.Apagar(); else if (Aceptar()) m_control.Encender(m_control.Fase == Fase.Error && m_control.Repetir);
    }
    void Emparejar()
    {
        if (Control_.Emparejado && MessageBox.Show(this, T.X("Pair another GamePad, or this one again if it won't connect.\n\nOnly one GamePad is saved at a time. If you cancel, the current one is kept.\n\nTurn the GamePad off first. Continue?", "Empareja otro mando, o este mismo si no conecta.\n\nSolo se guarda un mando a la vez. Si cancelas, se conserva el actual.\n\nApaga antes el mando. ¿Seguimos?"), "Padghost",
            MessageBoxButtons.YesNo, MessageBoxIcon.Question, MessageBoxDefaultButton.Button2) != DialogResult.Yes) return;
        if (m_control.Activo) { if (m_control.Fase == Fase.Esperando || m_control.Fase == Fase.Conectado) m_control.Reemparejar(); return; }
        if (!Aceptar()) return;
        m_control.Encender(true);
    }
    public void Mostrar()
    {
        Show();
        WindowState = FormWindowState.Normal;
        Activate();
    }
    public void Cerrar() { Salir(); }
    void Salir()
    {
        if (m_exit) return;
        m_exit = true;
        m_control.Apagar();
        Pintar();
        var t = new System.Windows.Forms.Timer { Interval = 200 };
        t.Tick += delegate { if (!m_control.Activo) { t.Stop(); m_tray.Visible = false; Application.Exit(); } };
        t.Start();
    }
    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        if (e.CloseReason == CloseReason.UserClosing && !m_exit)
        {
            e.Cancel = true;
            if (!m_control.Activo) { Salir(); return; }
            Hide(); // encendido: sigue junto al reloj
            if (!m_told) { m_told = true; m_tray.ShowBalloonTip(4000, T.X("Padghost is still on", "Padghost sigue encendido"), T.X("It's next to the clock. Right-click it to turn it off or exit.", "Está junto al reloj. Clic derecho para apagarlo o salir."), ToolTipIcon.Info); }
        }
        else if (e.CloseReason == CloseReason.WindowsShutDown) { m_control.Apagar(); m_control.Esperar(4000); }
        base.OnFormClosing(e);
    }
    void Pintar()
    {
        Fase f = m_control.Fase;
        string[] titles = T.Es
            ? new[] { "Apagado", "Espera: NO enciendas el mando", "Enciende el mando AHORA", "Empareja el mando", "GamePad conectado", "Apagando...", "No se ha podido encender", "Reenchufa el adaptador" }
            : new[] { "Off", "Wait: DON'T turn on the GamePad", "Turn on the GamePad NOW", "Pair your GamePad", "GamePad connected", "Turning off...", "It couldn't start", "Replug the WiFi adapter" };
        m_title.Text = titles[(int)f];
        int step = f == Fase.Reenchufar ? m_control.Guia.Paso : -1;
        if (step >= 0) m_title.Text = step == Reenchufe.Quitar ? T.X("UNPLUG the WiFi adapter", "QUITA el adaptador WiFi") : step == Reenchufe.Contar ? T.X("Wait ", "Espera ") + m_control.Guia.Quedan + "..."
            : step == Reenchufe.Poner ? T.X("PLUG IT BACK IN now", "PONLO otra vez AHORA") : T.X("Done, don't touch it", "Listo, no lo toques");
        m_title.ForeColor = step >= Reenchufe.Poner ? Verde : f == Fase.Encendiendo || f == Fase.Reenchufar || f == Fase.Error ? Rojo : f == Fase.Esperando || f == Fase.Conectado ? Verde : Texto;
        m_detail.Text = f == Fase.Encendiendo ? m_control.Detalle + T.X("\nIt takes about a minute. I'll tell you when.", "\nTarda un minuto más o menos. Te aviso cuando puedas.")
            : f == Fase.Apagado && m_control.Detalle == "" ? T.X("Leave the GamePad off and press Start.", "Deja el mando apagado y pulsa Empezar.") : m_control.Detalle;
        bool busy = f == Fase.Apagando || m_exit, on = f != Fase.Apagado && f != Fase.Error;
        m_main.Text = busy ? T.X("Turning off...", "Apagando...") : f == Fase.Encendiendo || f == Fase.Reenchufar ? T.X("Cancel", "Cancelar") : on ? T.X("Turn off", "Apagar") : f == Fase.Error ? T.X("Try again", "Probar otra vez") : T.X("Start", "Empezar");
        m_main.Enabled = !busy;
        m_main.BackColor = on ? Panel : Azul;
        m_main.Visible = f != Fase.Emparejar;
        m_usb.Enabled = !on && !busy;
        m_pair.Visible = !busy && (!on || f == Fase.Emparejar || f == Fase.Esperando || f == Fase.Conectado);
        m_pair.Text = f == Fase.Emparejar ? T.X("Cancel", "Cancelar") : f == Fase.Esperando ? T.X("Not connecting? Pair it again", "¿No conecta? Empareja otra vez")
            : f == Fase.Conectado ? T.X("Pair another GamePad", "Emparejar otro mando") : T.X("Pair a GamePad", "Emparejar un mando");
        m_tray_main.Text = m_main.Text;
        m_tray_main.Enabled = !busy;
        string tip = "Padghost: " + m_title.Text.TrimEnd('.');
        m_tray.Text = tip.Length > 63 ? tip.Substring(0, 63) : tip;
        if (f != m_last && f == Fase.Esperando && m_last == Fase.Encendiendo)
        {   // que se note que ya se puede: sonido y aviso, aunque la ventana este escondida
            System.Media.SystemSounds.Exclamation.Play();
            if (!Visible || ActiveForm != this) m_tray.ShowBalloonTip(8000, m_title.Text, m_control.Detalle, ToolTipIcon.Info);
        }
        if (step != m_step)
        {   // hay que levantarse a tocar el USB: la ventana se pone delante y suena en cada cambio
            if (step >= 0 && !m_exit)
            {
                if (!Visible) Show();
                if (WindowState == FormWindowState.Minimized) WindowState = FormWindowState.Normal;
                TopMost = true;
                if (step == Reenchufe.Quitar) System.Media.SystemSounds.Hand.Play(); else if (step == Reenchufe.Poner) System.Media.SystemSounds.Exclamation.Play(); else if (step == Reenchufe.Listo) System.Media.SystemSounds.Asterisk.Play();
            }
            else TopMost = false;
            m_step = step;
        }
        if (f != m_last && !Visible && f == Fase.Error) m_tray.ShowBalloonTip(5000, m_title.Text, m_control.Detalle, ToolTipIcon.Warning);
        m_last = f;
        Invalidate();
    }
    protected override void OnPaint(PaintEventArgs e)
    {
        var g = e.Graphics;
        g.SmoothingMode = SmoothingMode.AntiAlias;
        float k = ClientSize.Width / 520f;
        g.ScaleTransform(k, k);
        Fase f = m_control.Fase;
        Color light = f == Fase.Conectado || f == Fase.Esperando ? Color.FromArgb(40, 160, 90) : f == Fase.Encendiendo || f == Fase.Reenchufar || f == Fase.Error ? Color.FromArgb(205, 65, 55) :
            f == Fase.Emparejar ? Color.FromArgb(0, 120, 215) : Color.FromArgb(90, 100, 120);
        if (f == Fase.Reenchufar) { Usb(g, m_control.Guia.Paso); return; }
        Mando(g, new RectangleF(185, 26, 150, 88), light);
        string sign = f == Fase.Encendiendo ? T.X("WAIT", "ESPERA") : f == Fase.Esperando ? T.X("NOW", "AHORA") : f == Fase.Conectado ? "OK" : "";
        if (sign != "")
            using (var font = new Font("Segoe UI", 19, FontStyle.Bold, GraphicsUnit.Pixel))
            using (var center = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center, FormatFlags = StringFormatFlags.NoWrap })
                g.DrawString(sign, font, Brushes.White, new RectangleF(215, 40, 90, 56), center);
        if (f == Fase.Encendiendo)
        {
            using (var b = new SolidBrush(Panel)) g.FillRectangle(b, 110, 236, 300, 6);
            using (var b = new SolidBrush(Azul)) g.FillRectangle(b, 110, 236, 3f * m_control.Paso, 6);
        }
        int[] code = m_control.Codigo;
        if (f == Fase.Emparejar && code != null)
            for (int i = 0; i < 4; ++i)
            {
                var r = new RectangleF(94 + i * 86, 232, 74, 74);
                using (var b = new SolidBrush(Panel)) g.FillRectangle(b, r);
                bool red = code[i] == 1 || code[i] == 2;
                using (var b = new SolidBrush(red ? Color.FromArgb(255, 105, 95) : Texto))
                using (var font = new Font("Segoe UI Symbol", 40, GraphicsUnit.Pixel))
                using (var center = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
                    g.DrawString("\u2660\u2665\u2666\u2663".Substring(code[i], 1), font, b, r, center);
            }
    }
    // El adaptador, el puerto y la flecha de lo que toca hacer; debajo, los tres pasos.
    void Usb(Graphics g, int step)
    {
        Color now = step >= Reenchufe.Poner ? Color.FromArgb(40, 160, 90) : Color.FromArgb(205, 65, 55), metal = Color.FromArgb(178, 187, 204);
        float x = step == Reenchufe.Quitar ? 232 : step == Reenchufe.Listo ? 204 : 262; // a la derecha, fuera del puerto
        using (var b = new SolidBrush(metal)) g.FillRectangle(b, x, 57, 34, 26);
        using (var b = new SolidBrush(Fondo)) { g.FillRectangle(b, x + 8, 63, 6, 5); g.FillRectangle(b, x + 8, 72, 6, 5); }
        using (var b = new SolidBrush(Color.FromArgb(230, 234, 242))) g.FillRectangle(b, x + 34, 48, 78, 44);
        using (var b = new SolidBrush(now)) g.FillEllipse(b, x + 90, 64, 12, 12);
        using (var b = new SolidBrush(Panel)) g.FillRectangle(b, 130, 30, 76, 80);
        using (var p = new Pen(metal, 3)) g.DrawRectangle(p, 130, 30, 76, 80);
        using (var b = new SolidBrush(Fondo)) g.FillRectangle(b, 194, 53, 14, 34);
        if (step == Reenchufe.Quitar || step == Reenchufe.Poner)
        {
            float a = step == Reenchufe.Quitar ? 298 : 350, z = step == Reenchufe.Quitar ? 350 : 298, back = a < z ? -12 : 12;
            using (var p = new Pen(now, 7) { StartCap = LineCap.Round, EndCap = LineCap.Round, LineJoin = LineJoin.Round })
            {
                g.DrawLine(p, a, 28, z, 28);
                g.DrawLines(p, new[] { new PointF(z + back, 16), new PointF(z, 28), new PointF(z + back, 40) });
            }
        }
        string[] names = T.Es ? new[] { "1  Quitar", "2  Esperar", "3  Poner" } : new[] { "1  Unplug", "2  Wait", "3  Plug in" };
        using (var center = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
        using (var font = new Font("Segoe UI Semibold", 13, GraphicsUnit.Pixel))
            for (int i = 0; i < 3; ++i)
            {
                var r = new RectangleF(110 + i * 102, 228, 96, 26);
                using (var b = new SolidBrush(i < step ? Color.FromArgb(40, 160, 90) : i == step ? now : Panel)) g.FillRectangle(b, r);
                using (var b = new SolidBrush(i <= step ? Texto : Suave)) g.DrawString(names[i], font, b, r, center);
            }
    }
    // Dibujo propio de un mando con pantalla; el color de la pantalla indica el estado.
    public static void Mando(Graphics g, RectangleF r, Color light)
    {
        using (var path = new GraphicsPath())
        {
            float d = r.Height * 0.5f;
            path.AddArc(r.Left, r.Top, d, d, 180, 90);
            path.AddArc(r.Right - d, r.Top, d, d, 270, 90);
            path.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
            path.AddArc(r.Left, r.Bottom - d, d, d, 90, 90);
            path.CloseFigure();
            using (var b = new SolidBrush(Color.FromArgb(230, 234, 242))) g.FillPath(b, path);
        }
        using (var b = new SolidBrush(light)) g.FillRectangle(b, r.Left + r.Width * 0.24f, r.Top + r.Height * 0.16f, r.Width * 0.52f, r.Height * 0.62f);
        using (var b = new SolidBrush(Color.FromArgb(70, 80, 100)))
        {
            float s = r.Height * 0.2f;
            g.FillEllipse(b, r.Left + r.Width * 0.12f - s / 2, r.Top + r.Height * 0.32f - s / 2, s, s);
            g.FillEllipse(b, r.Right - r.Width * 0.12f - s / 2, r.Top + r.Height * 0.32f - s / 2, s, s);
            float w = s * 0.36f, x = r.Left + r.Width * 0.12f, y = r.Top + r.Height * 0.62f;
            g.FillRectangle(b, x - s / 2, y - w / 2, s, w);
            g.FillRectangle(b, x - w / 2, y - s / 2, w, s);
            float q = s * 0.36f, x2 = r.Right - r.Width * 0.12f;
            g.FillEllipse(b, x2 - q / 2, y - s / 2, q, q);
            g.FillEllipse(b, x2 - q / 2, y + s / 2 - q, q, q);
            g.FillEllipse(b, x2 - s / 2, y - q / 2, q, q);
            g.FillEllipse(b, x2 + s / 2 - q, y - q / 2, q, q);
        }
    }
    // Para revisar el aspecto sin encender nada.
    public static void Capturas(string dir)
    {
        var c = new Control_();
        var w = new Ventana(c);
        w.CreateControl();
        w.Rellenar(Adaptador.Leer("{\"Devices\":[{\"BusId\":\"4-14\",\"InstanceId\":\"USB\\\\VID_2001&PID_332A\\\\1\",\"Description\":\"D-Link\",\"PersistedGuid\":null,\"ClientIPAddress\":null}]}"), "");
        var states = new[] { Fase.Apagado, Fase.Encendiendo, Fase.Emparejar, Fase.Conectado, Fase.Error, Fase.Esperando, Fase.Reenchufar, Fase.Conectado, Fase.Emparejar };
        var texts = new[] { "", T.X("Turning on the antenna...", "Encendiendo la antena..."), Control_.Simbolos,
            Control_.ComoMenu, T.X("The adapter is in CD mode. Eject its CD drive in File Explorer and try again.", "El adaptador está en modo CD. Expulsa su unidad de CD en el Explorador de archivos y prueba otra vez."),
            T.X("Press its POWER button once and wait a few seconds.", "Pulsa una vez su botón POWER y espera unos segundos."), Control_.Reenchufa, Control_.Tranquilo, Control_.Tranquilo };
        for (int i = 0; i < states.Length; ++i)
        {
            c.Fase = states[i]; c.Detalle = texts[i]; c.Paso = 50; c.Codigo = i == 8 ? null : new[] { 0, 1, 2, 3 };
            w.Pintar();
            c.Guia.Paso = 0;
            using (var b = new Bitmap(w.Width, w.Height)) { w.Show(); Application.DoEvents(); w.DrawToBitmap(b, new Rectangle(Point.Empty, w.Size)); b.Save(Path.Combine(dir, "app" + i + ".png")); }
        }
        var first = new[] { Control_.Reenchufa, Control_.ReenchufaOtra, Control_.ReenchufaYa };
        for (int i = 0; i < 6; ++i)
        {
            c.Fase = Fase.Reenchufar; c.Guia.Paso = i < 4 ? i : 0; c.Detalle = Control_.TextoGuia(c.Guia.Paso, first[i < 4 ? 0 : i - 3]);
            w.Pintar();
            using (var b = new Bitmap(w.Width, w.Height)) { Application.DoEvents(); w.DrawToBitmap(b, new Rectangle(Point.Empty, w.Size)); b.Save(Path.Combine(dir, "usb" + i + ".png")); }
        }
    }
}

static class Programa
{
    [STAThread]
    static void Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Directory.CreateDirectory(Rutas.Datos);
        T.Leer(Rutas.Datos);
        if (args.Length == 2 && args[0] == "--capturas") { Ventana.Capturas(args[1]); return; }
        if (args.Length == 3 && args[0] == "--leer") { var o = new StringBuilder(); foreach (var a in Adaptador.Leer(File.ReadAllText(args[1]))) o.AppendLine(a.Puerto + " | " + a.Id + " | " + a.Controlador + " | " + a.Familia + " | " + a); File.WriteAllText(args[2], o.ToString()); return; }
        bool first;
        using (var show = new EventWaitHandle(false, EventResetMode.AutoReset, "Padghost.Mostrar"))
        using (var quit = new EventWaitHandle(false, EventResetMode.AutoReset, "Padghost.Salir"))
        using (var sleep = new EventWaitHandle(false, EventResetMode.AutoReset, "Padghost.Suspender"))
        using (new Mutex(true, "Padghost.Unica", out first))
        {
            if (args.Length == 1 && args[0] == "--salir") { if (!first) quit.Set(); return; }
            if (!first) { show.Set(); return; } // ya estaba abierta: se ensena esa
            try { if (new FileInfo(Rutas.Dato("app.log")).Length > 1000000) File.Delete(Rutas.Dato("app.log")); } catch (IOException) { }
            bool suspend = false;
            var control = new Control_();
            var window = new Ventana(control);
            window.Bandeja();
            var handle = window.Handle;
            new Thread(delegate()
            {
                while (true)
                {
                    int which = WaitHandle.WaitAny(new WaitHandle[] { show, quit, sleep });
                    if (which == 2) suspend = true; // antes se apaga todo: el adaptador no aguanta la suspension
                    try { window.BeginInvoke(which == 0 ? (Action)window.Mostrar : (Action)delegate { window.Cerrar(); }); } catch (InvalidOperationException) { return; }
                }
            }) { IsBackground = true }.Start();
            window.Show();
            window.Buscar();
            if (Control_.Emparejado) control.Encender(false); // doble clic y listo
            Application.Run();
            if (suspend) Application.SetSuspendState(PowerState.Suspend, false, false);
        }
    }
}
