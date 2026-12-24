// Padghost: the window that starts, watches and turns off everything needed to use the GamePad with Windows.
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
[assembly: AssemblyVersion("0.2.0.0")]

class Failure : Exception { public Failure(string text) : base(text) { } }
class Cancelled : Exception { }

static class Paths
{
    public static readonly string App = AppDomain.CurrentDomain.BaseDirectory;
    public static readonly string Engine = Path.Combine(App, "motor");
    public static readonly string Data = Path.Combine(App, "datos");
    static readonly string ProgramFolder = Environment.GetEnvironmentVariable("ProgramW6432") ?? Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
    public static readonly string Barista = Path.Combine(ProgramFolder, @"Barista\runtime");
    public static readonly string Usbipd = Path.Combine(ProgramFolder, @"usbipd-win\usbipd.exe");
    public static string DataFile(string name) { return Path.Combine(Data, name); }
    // Reads a log even while another program is writing it.
    public static string Read(string name)
    {
        try
        {
            using (var f = new FileStream(DataFile(name), FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            using (var r = new StreamReader(f, Encoding.UTF8)) return r.ReadToEnd();
        }
        catch (IOException) { return ""; }
    }
    static readonly object s_lock = new object();
    public static void Log(string text)
    {
        lock (s_lock)
            try { File.AppendAllText(DataFile("app.log"), DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss ") + text + "\r\n"); }
            catch (IOException) { }
    }
}

static class Win
{
    [StructLayout(LayoutKind.Sequential)] struct PowerThrottling { public uint Version, Control, State; }
    [DllImport("kernel32.dll")] static extern bool SetProcessInformation(IntPtr process, int kind, ref PowerThrottling info, int size);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr CreateJobObjectW(IntPtr security, string name);
    [DllImport("kernel32.dll")] static extern bool SetInformationJobObject(IntPtr job, int kind, byte[] info, int size);
    [DllImport("kernel32.dll")] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    static readonly IntPtr s_job = CreateJob();
    static IntPtr CreateJob()
    {
        IntPtr job = CreateJobObjectW(IntPtr.Zero, null);
        var info = new byte[IntPtr.Size == 8 ? 144 : 112]; // JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        BitConverter.GetBytes(0x2000).CopyTo(info, 16);     // KILL_ON_JOB_CLOSE
        SetInformationJobObject(job, 9, info, info.Length);
        return job;
    }
    // If this app dies suddenly, Windows closes the process too.
    public static void Tie(Process p) { AssignProcessToJobObject(s_job, p.Handle); }
    // Windows lowers the clock precision in the background, and Linux then freezes while booting.
    public static void PreciseClock(Process p)
    {
        var info = new PowerThrottling { Version = 1, Control = 1 | 4, State = 0 };
        if (!SetProcessInformation(p.Handle, 4, ref info, 12)) Paths.Log("Warning: the precise clock could not be enabled");
    }
}

class Adapter
{
    public const string Tested = "2001:332a"; // D-Link AX9U
    public string Id, Port, Name, Driver;
    public bool Shared, Busy;
    public string Family { get { return Driver.StartsWith("rtw89") ? "rtw89" : "other"; } }
    public override string ToString() { return Name + (Id == Tested ? "" : "  (sin probar)"); }

    static Dictionary<string, string> s_known;
    static Dictionary<string, string> KnownIds()
    {
        if (s_known != null) return s_known;
        var known = new Dictionary<string, string>();
        foreach (string line in File.ReadAllLines(Path.Combine(Paths.Engine, "adaptadores.txt")))
        {
            string[] part = line.Split(' ');
            if (part.Length == 2 && line[0] != '#') known[part[0]] = part[1];
        }
        return s_known = known;
    }
    public static string Usbipd(string args, out int code)
    {
        var info = new ProcessStartInfo(Paths.Usbipd, args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, StandardOutputEncoding = Encoding.UTF8 };
        using (var p = Process.Start(info))
        {
            string text = p.StandardOutput.ReadToEnd();
            p.WaitForExit();
            code = p.ExitCode;
            return text;
        }
    }
    public static List<Adapter> Read(string json)
    {
        var found = new List<Adapter>();
        var state = new JavaScriptSerializer().Deserialize<Json>(json);
        foreach (Json d in (IEnumerable)state["Devices"])
        {
            var m = System.Text.RegularExpressions.Regex.Match(Convert.ToString(d["InstanceId"]), "VID_([0-9A-F]{4})&PID_([0-9A-F]{4})", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
            string id = (m.Groups[1].Value + ":" + m.Groups[2].Value).ToLowerInvariant(), bus = d["BusId"] as string, driver;
            if (!m.Success || string.IsNullOrEmpty(bus) || !KnownIds().TryGetValue(id, out driver)) continue;
            found.Add(new Adapter { Id = id, Port = bus, Driver = driver, Shared = d["PersistedGuid"] != null, Busy = d["ClientIPAddress"] != null,
                Name = id == Tested ? "D-Link AX9U" : ShortName(Convert.ToString(d["Description"]), id) });
        }
        found.Sort(delegate(Adapter a, Adapter b) { int c = (b.Id == Tested).CompareTo(a.Id == Tested); return c != 0 ? c : string.CompareOrdinal(a.Port, b.Port); });
        return found;
    }
    // usbipd joins the names of all the parts of the device: we want the WiFi one.
    static string ShortName(string text, string id)
    {
        string best = null;
        foreach (string part in text.Split(','))
            if (System.Text.RegularExpressions.Regex.IsMatch(part, "wi-?fi|wireless|wlan|802\\.11|\\bA[CX]\\d", System.Text.RegularExpressions.RegexOptions.IgnoreCase)) { best = part.Trim(); break; }
        if (string.IsNullOrEmpty(best)) best = T.X("WiFi adapter ", "Adaptador WiFi ") + id;
        return best.Length > 44 ? best.Substring(0, 43) + "\u2026" : best;
    }
    public static List<Adapter> All()
    {
        if (!File.Exists(Paths.Usbipd)) return new List<Adapter>();
        int code;
        return Read(Usbipd("state", out code));
    }
    // The one chosen in the window; if there is none or it isn't plugged in, the first one.
    public static Adapter Chosen()
    {
        var all = All();
        string saved = Paths.Read("adaptador.txt").Trim();
        foreach (var a in all) if (a.Id == saved) return a;
        return all.Count > 0 ? all[0] : null;
    }
    // Many show up first as a CD drive with their installer.
    public static bool InCdMode()
    {
        int code;
        string list = Usbipd("list", out code).ToLowerInvariant();
        return list.Contains("0bda:1a2b") || list.Contains("0e8d:2870");
    }
}

// Barista's virtual machine and our two programs that go with it.
class Machine
{
    readonly Func<bool> m_cancel;
    readonly BlockingCollection<string> m_lines = new BlockingCollection<string>();
    Process m_linux, m_bridge, m_screen;
    int m_port;
    string m_key;
    public bool CanCancel = true;

    public Machine(Func<bool> cancel) { m_cancel = cancel; }

    static int FreePort()
    {
        var l = new TcpListener(IPAddress.Loopback, 0);
        l.Start();
        try { return ((IPEndPoint)l.LocalEndpoint).Port; } finally { l.Stop(); }
    }
    static Process Launch(string exe, string args, string log, bool keep_output)
    {
        var info = new ProcessStartInfo(exe, args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardInput = true,
            RedirectStandardOutput = true, RedirectStandardError = true, WorkingDirectory = Paths.Data };
        return Launch(info, log, keep_output);
    }
    static Process Launch(ProcessStartInfo info, string log, bool keep_output)
    {
        var file = new StreamWriter(new FileStream(Paths.DataFile(log), FileMode.Create, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete), new UTF8Encoding(false)) { AutoFlush = true };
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
    static string EscapeCommas(string path) { return path.Replace(",", ",,"); }

    public void Boot(Adapter usb_device, string country)
    {
        var recipe = new JavaScriptSerializer().Deserialize<Json>(File.ReadAllText(Path.Combine(Paths.Barista, @"provision\recipe.json")));
        string disk = Path.Combine(Paths.Barista, "guest-" + recipe["backendId"] + ".qcow2"), state = Paths.DataFile("emparejamiento.raw");
        if (!File.Exists(state)) using (var f = File.Create(state)) f.SetLength(64 * 1024 * 1024);

        int usb = FreePort();
        File.WriteAllText(Paths.DataFile("limite.txt"), "0 0"); // no speed limit
        File.Delete(Paths.DataFile("usb.log"));
        m_bridge = Launch(Path.Combine(Paths.Engine, "UsbPuente.exe"), usb + " " + Q(Paths.DataFile("limite.txt")) + " " + usb_device.Driver, "usb.log", true);
        Win.Tie(m_bridge);
        for (int i = 0; i < 50 && !Paths.Read("usb.log").Contains("ready"); ++i) Thread.Sleep(100);
        do m_port = FreePort(); while (m_port == usb);
        var random = new byte[32];
        using (var r = RandomNumberGenerator.Create()) r.GetBytes(random);
        m_key = BitConverter.ToString(random).Replace("-", "").ToLowerInvariant(); // single use

        // Linux changes live in memory only: Barista's disk is opened as a snapshot and is never modified.
        string script = File.ReadAllText(Path.Combine(Paths.Engine, "diagnostico.sh")).Replace("\r\n", "\n")
            .Replace("@CLOCK@", Convert.ToBase64String(File.ReadAllBytes(Path.Combine(Paths.Engine, "reloj.py")))).Replace("@IDLE@", Convert.ToBase64String(File.ReadAllBytes(Path.Combine(Paths.Engine, "espera.i420.gz")))).Replace("@COUNTRY@", country).Replace("@FAMILY@", usb_device.Family);
        File.WriteAllText(Paths.DataFile("arranque.conf"), "f+~ /opt/barista-test/dispatch.sh 0644 root root - " +
            Convert.ToBase64String(new UTF8Encoding(false).GetBytes(script)) + "\n", new UTF8Encoding(false));

        var a = new List<string> { "-L", Path.Combine(Paths.Barista, @"qemu\share"), "-accel", "whpx", "-m", "3072", "-smp", "3",
            "-display", "none", "-no-reboot", "-monitor", "none", "-nic", "none",
            "-serial", "file:" + Paths.DataFile("linux-kernel.log"), "-serial", "file:" + Paths.DataFile("linux-servicio.log"),
            "-drive", "if=none,id=os,format=qcow2,snapshot=on,file=" + EscapeCommas(disk), "-device", "virtio-blk-pci,drive=os,bootindex=1",
            "-drive", "if=none,id=state,format=raw,file=" + EscapeCommas(state), "-device", "virtio-blk-pci,drive=state,serial=barista-state",
            "-fw_cfg", "name=opt/barista/control,string=1", "-chardev", "stdio,id=control,signal=off", "-device", "virtio-serial-pci",
            "-device", "virtserialport,chardev=control,name=org.barista.control.1",
            "-fw_cfg", "name=opt/io.systemd.credentials/tmpfiles.extra,file=" + EscapeCommas(Paths.DataFile("arranque.conf")),
            "-fw_cfg", "name=opt/barista/busid,string=" + usb_device.Port,
            "-chardev", "socket,id=usb,host=127.0.0.1,port=" + usb + ",nodelay=on", "-device", "virtserialport,chardev=usb,name=org.barista.usb.1",
            "-fw_cfg", "name=opt/barista/media-token,string=" + m_key,
            "-chardev", "socket,id=media,host=127.0.0.1,port=" + m_port + ",server=on,wait=off,nodelay=on",
            "-device", "virtserialport,chardev=media,name=org.barista.media.1" };
        foreach (string log in new[] { "linux-kernel", "linux-servicio" })
            if (File.Exists(Paths.DataFile(log + ".log")))
            {   // the previous attempt's log is kept: if it failed, the reason is there
                File.Copy(Paths.DataFile(log + ".log"), Paths.DataFile(log + "-anterior.log"), true);
                File.Delete(Paths.DataFile(log + ".log"));
            }
        m_linux = Launch(Path.Combine(Paths.Barista, @"qemu\qemu-system-x86_64.exe"), string.Join(" ", a.ConvertAll(Q).ToArray()), "qemu.log", false);
        Win.Tie(m_linux);
        Win.PreciseClock(m_linux);
        // Some games use the whole CPU while loading; without this Linux runs late and the GamePad drops.
        try { m_linux.PriorityClass = ProcessPriorityClass.High; }
        catch (System.ComponentModel.Win32Exception e) { Paths.Log("Warning: " + e.Message); }
        catch (InvalidOperationException) { }
        var output = m_linux.StandardOutput;
        new Thread(delegate()
        {
            try { string line; while ((line = output.ReadLine()) != null) m_lines.Add(line); } catch (IOException) { }
            m_lines.CompleteAdding();
        }) { IsBackground = true }.Start();
    }
    // false: Linux froze while booting (it happens sometimes) and we have to try again.
    public bool WaitForBoot()
    {
        var limit = Stopwatch.StartNew();
        while (limit.Elapsed.TotalSeconds < 90)
        {
            var m = Receive(1, null, false);
            if (m != null) return Flag(m, "ready");
            if (Paths.Read("linux-kernel.log").Contains("Kernel panic")) return false;
        }
        return false;
    }
    Json Receive(double seconds, string id, bool must)
    {
        var limit = Stopwatch.StartNew();
        while (limit.Elapsed.TotalSeconds < seconds)
        {
            if (CanCancel && m_cancel()) throw new Cancelled();
            string line;
            if (!m_lines.TryTake(out line, 200))
            {
                if (m_lines.IsCompleted) throw new Failure(T.X("The virtual machine closed.\n", "La máquina virtual se ha cerrado.\n") + Paths.Read("qemu.log").Trim());
                continue;
            }
            Json m;
            try { m = new JavaScriptSerializer().Deserialize<Json>(line); }
            catch (ArgumentException) { continue; }
            catch (InvalidOperationException) { continue; }
            if (m != null && (id == null || Field(m, "id") == id)) return m;
        }
        if (must) throw new Failure(T.X("Linux did not answer in time.", "Linux no ha respondido a tiempo."));
        return null;
    }
    public object Request(string method, double seconds, Json extra)
    {
        string id = Guid.NewGuid().ToString("N");
        var m = new Json { { "version", 1 }, { "id", id }, { "method", method } };
        if (extra != null) foreach (var e in extra) m[e.Key] = e.Value;
        var bytes = new UTF8Encoding(false).GetBytes(new JavaScriptSerializer().Serialize(m) + "\n");
        m_linux.StandardInput.BaseStream.Write(bytes, 0, bytes.Length);
        m_linux.StandardInput.BaseStream.Flush();
        var reply = Receive(seconds, id, true);
        if (!Flag(reply, "ok")) throw new Failure(method + ": " + Field(reply, "error"));
        return reply.ContainsKey("result") ? reply["result"] : null;
    }
    public static string Field(Json m, string key) { return m.ContainsKey(key) && m[key] != null ? Convert.ToString(m[key], CultureInfo.InvariantCulture) : ""; }
    public static bool Flag(Json m, string key) { return m.ContainsKey(key) && m[key] is bool && (bool)m[key]; }

    // Opens (or reopens) the program that takes Windows to the GamePad.
    public void StartScreen()
    {
        if (m_screen != null && !m_screen.HasExited) return;
        if (m_screen != null) Paths.Log("PadghostEngine closed (" + m_screen.ExitCode + "): opening it again");
        var info = new ProcessStartInfo(Path.Combine(Paths.Engine, "PadghostEngine.exe")) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardInput = true,
            RedirectStandardOutput = true, RedirectStandardError = true, WorkingDirectory = Paths.Data };
        info.EnvironmentVariables["PADGHOST_PORT"] = m_port.ToString();
        info.EnvironmentVariables["PADGHOST_KEY"] = m_key;
        info.EnvironmentVariables["PADGHOST_HOME"] = Controller.HomeIsFree ? "1" : "0";
        m_screen = Launch(info, "engine.log", true);
    }
    static void KillProcess(Process p)
    {
        try { if (p != null && !p.HasExited) { p.Kill(); p.WaitForExit(5000); } }
        catch (InvalidOperationException) { }
        catch (System.ComponentModel.Win32Exception) { }
    }
    public void Shutdown(bool clean)
    {
        CanCancel = false;
        if (m_screen != null && !m_screen.HasExited)
        {   // when the pipe closes, PadghostEngine puts the monitors back and exits
            m_screen.StandardInput.Close();
            m_screen.WaitForExit(6000);
        }
        KillProcess(m_screen);
        if (clean && m_linux != null && !m_linux.HasExited)
            try { Request("Shutdown", 45, null); m_linux.WaitForExit(20000); }
            catch (Failure) { }
            catch (IOException) { }
        KillProcess(m_linux);
        KillProcess(m_bridge);
    }
}

enum Phase { Off, Starting, Waiting, Pairing, Connected, Stopping, Error, Replug }

// Guides the user to unplug and replug the adapter. When Linux shuts down, the adapter disappears from Windows
// for a moment without anyone touching it: that doesn't count as unplugging.
class ReplugGuide
{
    public const int Remove = 0, Countdown = 1, PlugIn = 2, Ready = 3;
    public int Step;
    public int SecondsLeft = 3;        // seconds left before plugging it back in
    double m_here = -1, m_away = -1;
    bool m_seen;
    public int Look(bool here, double t)
    {
        if (here) { m_away = -1; if (m_here < 0) m_here = t; } else { m_here = -1; if (m_away < 0) m_away = t; }
        if (Step == Remove)
        {
            if (here) m_seen = m_seen || t - m_here >= 2;
            else if (t - m_away >= (m_seen ? 0.8 : 6)) Step = Countdown; // we haven't seen it stay put yet, so it may just be the shutdown
        }
        if (Step == Countdown && !here)
        {
            SecondsLeft = Math.Max(1, (int)Math.Ceiling(3 - (t - m_away)));
            if (t - m_away >= 3) Step = PlugIn;
        }
        if ((Step == Countdown || Step == PlugIn) && here && t - m_here >= 1) Step = Ready;
        return Step;
    }
}

class Controller
{
    public ReplugGuide Guide = new ReplugGuide();
    int m_stuck;                  // adapter freezes in a row
    public Phase Phase = Phase.Off;
    public string Detail = "";
    public int[] Code;          // symbols to tap while pairing
    public int Step;              // 0-100 while starting
    public bool AutoOff = true;
    public volatile bool Retry; // if pairing fails, 'Try again' pairs again
    string m_used;                // adapter used last time
    public event Action Changed;
    Thread m_thread;
    protected volatile bool m_stop;
    bool m_again;                 // after turning off, start again to pair
    readonly object m_turn = new object();
    static readonly double s_wait = ReadWait();
    static double ReadWait()
    {
        double v;
        return double.TryParse(Environment.GetEnvironmentVariable("PADGHOST_MINUTES"), NumberStyles.Float, CultureInfo.InvariantCulture, out v) ? v : 5;
    }

    public bool Active { get { return m_thread != null && m_thread.IsAlive; } }
    public static bool Paired { get { return File.Exists(Paths.DataFile("emparejamiento.raw")); } }

    void SetPhase(Phase fase, string detail, int step)
    {
        if (fase != Phase || detail != Detail) Paths.Log(fase + ": " + detail.Replace("\n", " "));
        Phase = fase;
        Detail = detail;
        Step = step;
        if (Changed != null) Changed();
    }
    public void TurnOn(bool pair)
    {
        if (Active) return;
        m_stop = m_again = false;
        m_stuck = 0;
        Code = null;
        m_thread = new Thread(delegate() { Work(pair); }) { IsBackground = true };
        m_thread.Start();
    }
    public void TurnOff() { lock (m_turn) { m_again = false; m_stop = true; } }
    // With everything running: shuts down cleanly and starts again in pairing mode (another GamePad or the same one).
    public void PairAgain() { lock (m_turn) if (Active && !m_stop) m_again = m_stop = true; }
    public bool WaitFor(int ms) { return m_thread == null || m_thread.Join(ms); }

    static string Missing()
    {
        if (!Directory.Exists(Paths.Barista)) return T.X("The GamePad connection (Barista) is missing. Open the installer to add it.", "Falta la conexión con el mando (Barista). Abre Padghost Setup para añadirla.");
        if (!File.Exists(Paths.Usbipd)) return T.X("usbipd-win is missing. Open the installer to add it.", "Falta usbipd-win. Abre Padghost Setup para añadirlo.");
        if (Directory.GetFiles(Paths.Barista, "guest-*.qcow2").Length == 0) return T.X("The setup is not finished. Open the installer to complete it.", "Falta preparar el Linux de Barista. Abre Padghost Setup para terminar.");
        foreach (string f in new[] { "PadghostEngine.exe", "UsbPuente.exe", "diagnostico.sh", "reloj.py", "espera.i420.gz", "adaptadores.txt" })
            if (!File.Exists(Path.Combine(Paths.Engine, f))) return T.X("Missing file motor\\" + f + ". Download the full app again.", "Falta el archivo motor\\" + f + ". Vuelve a descargar la app completa.");
        return null;
    }
    static string Country()
    {
        try { return RegionInfo.CurrentRegion.TwoLetterISORegionName; } catch (ArgumentException) { return "ES"; }
    }
    static void Share(string bus)
    {   // first time only: Windows asks for administrator permission
        try
        {
            using (var p = Process.Start(new ProcessStartInfo(Paths.Usbipd, "bind --busid " + bus) { Verb = "runas", UseShellExecute = true, WindowStyle = ProcessWindowStyle.Hidden }))
                if (p != null) p.WaitForExit(60000);
        }
        catch (System.ComponentModel.Win32Exception) { throw new Failure(T.X("Administrator permission is needed the first time, to use the adapter.", "Hace falta tu permiso de administrador la primera vez, para poder usar el adaptador.")); }
        var a = Adapter.All().Find(delegate(Adapter x) { return x.Port == bus; });
        if (a == null || !a.Shared) throw new Failure(T.X("The adapter could not be prepared.", "No se ha podido preparar el adaptador."));
    }

    // The chip has frozen: only cutting its power fixes it.
    class Stuck : Failure { public Stuck(string text) : base(text) { } }
    public static string ReplugText { get { return T.X("It got stuck, and only cutting its power fixes it. Take it out of the USB port: I'll tell you when to put it back.", "Se ha bloqueado y solo se arregla quitándole la corriente. Sácalo del USB: te aviso cuando haya que ponerlo."); } }
    public static string ReplugAgainText { get { return T.X("It's still stuck. Take it out again and, this time, put it in another USB port.", "Sigue bloqueado. Sácalo otra vez y, ahora, ponlo en otro puerto USB."); } }
    public static string ReplugPairedText { get { return T.X("Your GamePad is already paired. Only the adapter got stuck: take it out of the USB port and I'll tell you when to put it back.", "Tu mando ya está emparejado. Solo se ha bloqueado el adaptador: sácalo del USB y te aviso cuando haya que ponerlo."); } }
    public static string GuideText(int step, string first)
    {
        return step == ReplugGuide.Remove ? first : step == ReplugGuide.Countdown ? T.X("Good. Don't plug it in yet.", "Bien. No lo enchufes todavía.")
            : step == ReplugGuide.PlugIn ? T.X("Put it back in the USB port.", "Vuelve a ponerlo en el USB.") : T.X("Leave it plugged in. I'll continue by myself.", "Déjalo puesto. Yo sigo solo.");
    }

    // Waits for it to be unplugged and plugged in again. false if cancelled.
    bool WaitForReplug(string text)
    {
        var guide = new ReplugGuide();
        Guide = guide;
        for (var t = Stopwatch.StartNew(); !m_stop; Thread.Sleep(300))
        {
            bool here = Adapter.All().Exists(delegate(Adapter a) { return a.Id == m_used; });
            int step = guide.Look(here, t.Elapsed.TotalSeconds);
            SetPhase(Phase.Replug, GuideText(step, text), 5);
            if (step == ReplugGuide.Ready) { for (int i = 0; i < 30 && !m_stop; ++i) Thread.Sleep(100); return !m_stop; } // Windows has just recognised it
        }
        return false;
    }
    // HOME is only free if Barista could be patched (see diagnostico.sh).
    public static bool HomeIsFree { get { return Paths.Read("linux-servicio.log").Contains("own HOME"); } }
    public static string HowToMenu { get { return HomeIsFree ? T.X("Press HOME on the GamePad to open the menu.", "Pulsa HOME en el mando para abrir el menú.") : T.X("On the GamePad, press + and − together to open the menu.", "En el mando, pulsa + y − a la vez para abrir el menú."); } }
    public static string SymbolsText { get { return T.X("Press the red SYNC button on the back, then tap these symbols in order. If the GamePad says it couldn't connect, just wait 10 seconds.", "Pulsa el botón rojo SYNC de detrás y toca estos símbolos en orden. Si el mando dice que no se ha conectado, espera 10 segundos."); } }
    // After pairing, the GamePad says it failed and a few seconds later it connects by itself.
    public static string StayCalmText { get { return T.X("Paired! The GamePad may say it couldn't connect. Don't touch it: it connects by itself in about 10 seconds.", "¡Emparejado! El mando puede decir que no se ha conectado. No toques nada: conecta solo en unos 10 segundos."); } }
    // After turning off, the adapter takes a few seconds to return to Windows: wait for that one, not another.
    protected static Adapter WaitForAdapter(Func<Adapter> find, string id, double seconds, Func<bool> stop)
    {
        for (var t = Stopwatch.StartNew(); ; Thread.Sleep(400))
        {
            var a = find();
            if (a != null && !a.Busy && (id == null || a.Id == id) || stop() || t.Elapsed.TotalSeconds >= seconds) return a;
        }
    }
    void Work(bool pair)
    {
        for (;;)
        {
            while (Intento(ref pair)) { }
            Retry = pair;
            lock (m_turn)
            {
                if (!m_again) return;
                m_again = m_stop = false;
            }
            pair = true;
        }
    }
    // true: we have to start over.
    protected virtual bool Intento(ref bool pair)
    {
        string blocked = null;
        Machine m = null;
        string error = null, end = "";
        bool clean = true, saved = false, paired = false;
        try
        {
            SetPhase(Phase.Starting, T.X("Looking for the WiFi adapter...", "Buscando el adaptador WiFi..."), 5);
            string missing = Missing();
            if (missing != null) throw new Failure(missing);
            var usb = WaitForAdapter(Adapter.Chosen, m_used, m_used == null ? 0 : 20, delegate { return m_stop; });
            if (m_stop) throw new Cancelled();
            if (usb == null)
                throw new Failure(Adapter.InCdMode() ? T.X("The adapter is in CD mode. Eject its CD drive in File Explorer and try again.", "El adaptador está en modo CD. Expulsa su unidad de CD en el Explorador de archivos y prueba otra vez.")
                    : T.X("No compatible USB WiFi adapter found. Check that it is plugged in.", "No encuentro ningún adaptador WiFi USB compatible. Comprueba que está enchufado."));
            if (usb.Busy) throw new Failure(T.X("Another program is using the adapter. Close Barista and try again.", "Otro programa está usando el adaptador. Cierra Barista y prueba otra vez."));
            if (!usb.Shared) Share(usb.Port);
            m_used = usb.Id;
            string country = Country(), state = Paths.DataFile("emparejamiento.raw");
            if (pair && File.Exists(state)) { File.Copy(state, Paths.DataFile("emparejamiento-anterior.raw"), true); saved = true; }
            bool ready = false;
            for (int i = 0; i < 4 && !ready; ++i)
            {
                SetPhase(Phase.Starting, T.X("Starting up...", "Arrancando el sistema del mando..."), 15);
                m = new Machine(delegate { return m_stop; });
                m.Boot(usb, country);
                ready = m.WaitForBoot();
                if (!ready) { m.Shutdown(false); m = null; }
            }
            if (!ready) throw new Failure(T.X("The system could not start. Try again in a moment.", "El sistema del mando no arranca. Prueba otra vez en un momento."));
            SetPhase(Phase.Starting, T.X("Connecting the WiFi adapter...", "Conectando el adaptador..."), 35);
            IList radios;
            try { radios = m.Request("ListAdapters", 160, null) as IList; }
            catch (Failure e)
            {
                if (e.Message.Contains("did not create a wireless interface")) throw new Stuck(ReplugText);
                throw;
            }
            if (radios == null || radios.Count == 0) throw new Stuck(ReplugText);
            string radio = Machine.Field((Json)radios[0], "usbId");
            Paths.Log("Adapter " + usb.Id + " (" + usb.Driver + "), creates networks: " + Machine.Flag((Json)radios[0], "ap"));
            if (!Machine.Flag((Json)radios[0], "ap")) throw new Failure(T.X("This adapter can't create WiFi networks, so it won't work with the GamePad.", "Este adaptador no puede crear redes WiFi, así que no sirve para el GamePad."));
            SetPhase(Phase.Starting, T.X("Turning on the antenna...", "Encendiendo la antena..."), 50);
            for (var t = Stopwatch.StartNew(); !Paths.Read("linux-servicio.log").Contains("ANTENNA READY"); Thread.Sleep(500))
            {
                if (m_stop) throw new Cancelled();
                if (Paths.Read("linux-servicio.log").Contains("ANTENNA NO5GHZ")) throw new Failure(T.X("This adapter only supports 2.4 GHz WiFi, and the GamePad needs 5 GHz.", "Este adaptador solo usa WiFi de 2,4 GHz y el GamePad necesita 5 GHz."));
                if (t.Elapsed.TotalSeconds > 150) throw new Stuck(ReplugText);
            }
            SetPhase(Phase.Starting, T.X("Creating the GamePad network...", "Creando la red del mando..."), 75);
            pair = pair || Machine.Flag((Json)m.Request("GetStatus", 40, null), "needsPairing");
            int[] code = null;
            if (pair)
            {
                code = new int[4];
                var b = new byte[4];
                using (var r = RandomNumberGenerator.Create()) r.GetBytes(b);
                for (int i = 0; i < 4; ++i) code[i] = b[i] & 3;
                m.Request("Pair", 150, new Json { { "country", country }, { "usbId", radio }, { "code", string.Concat(code) } });
            }
            else m.Request("Start", 150, new Json { { "country", country }, { "usbId", radio } });

            bool symbols = false;
            Stopwatch done = null; // since the symbols were tapped
            var off = Stopwatch.StartNew();
            while (!m_stop)
            {
                var s = (Json)m.Request("GetStatus", 40, null);
                string phase = Machine.Field(s, "phase"), problem = Machine.Field(s, "error");
                if (problem != "" || phase == "failed")
                {
                    if (Machine.Field(s, "errorCode") != "AP_START_FAILED") throw new Failure((problem == "" ? T.X("The connection failed", "La conexión ha fallado") : problem) + " (" + Machine.Field(s, "errorCode") + ")");
                    if (!symbols) throw new Stuck(ReplugText);
                    paired = true;
                    pair = false; // the keys are already saved: only the normal network is left to start
                    throw new Stuck(ReplugPairedText);
                }
                if (phase == "runtime" || phase == "pairing") m_stuck = 0; // the antenna works
                if (symbols && done == null && phase != "pairing") done = Stopwatch.StartNew();
                bool just = done != null && done.Elapsed.TotalSeconds < 30;
                if (Machine.Flag(s, "connected"))
                {
                    m.StartScreen();
                    paired = true;
                    pair = false;
                    off.Restart();
                    Code = null;
                    SetPhase(Phase.Connected, just ? StayCalmText : Controller.HowToMenu, 100);
                }
                else if (phase == "pairing")
                {
                    off.Restart();
                    Code = code;
                    symbols = code != null;
                    SetPhase(Phase.Pairing, SymbolsText, 100);
                }
                else
                {
                    if (phase != "runtime") off.Restart(); else if (symbols) { paired = true; pair = false; }
                    Code = null;
                    if (AutoOff && off.Elapsed.TotalMinutes >= s_wait) { end = T.X("It turned itself off because the GamePad was off for a while.", "Se ha apagado solo porque el mando llevaba un rato apagado."); break; }
                    if (phase == "runtime" && just) SetPhase(Phase.Pairing, StayCalmText, 100);
                    else if (phase == "runtime") SetPhase(Phase.Waiting, off.Elapsed.TotalSeconds < 45
                        ? T.X("Press its POWER button once and wait a few seconds.", "Pulsa una vez su botón POWER y espera unos segundos.")
                        : T.X("Not connecting? Turn the GamePad off, wait 5 seconds and turn it on again.", "¿No conecta? Apaga el mando, espera 5 segundos y enciéndelo otra vez."), 100);
                    else SetPhase(Phase.Starting, T.X("Creating the GamePad network...", "Creando la red del mando..."), 85);
                }
                for (int i = 0; i < 10 && !m_stop; ++i) Thread.Sleep(100);
            }
        }
        catch (Cancelled) { }
        catch (Stuck e) { blocked = e.Message; }
        catch (Failure e) { error = e.Message; }
        catch (Exception e) { error = T.X("Something went wrong: ", "Algo ha fallado: ") + e.Message; Paths.Log(e.ToString()); }
        Code = null;
        if (m != null)
        {
            SetPhase(Phase.Stopping, T.X("Putting your PC back as it was...", "Dejando tu PC como estaba..."), 0);
            try { m.Shutdown(clean); } catch (Exception e) { Paths.Log(e.ToString()); }
        }
        if (saved && !paired) RestorePairing();
        if (blocked != null && WaitForReplug(++m_stuck > 1 && blocked == ReplugText ? ReplugAgainText : blocked)) return true;
        if (error != null) SetPhase(Phase.Error, error, 0); else if (!m_again) SetPhase(Phase.Off, end, 0);
        return false;
    }
    // Cancelled or failed before pairing: the previous GamePad is still valid.
    protected static void RestorePairing()
    {
        try { File.Copy(Paths.DataFile("emparejamiento-anterior.raw"), Paths.DataFile("emparejamiento.raw"), true); Paths.Log("The previous GamePad is kept"); }
        catch (IOException e) { Paths.Log(e.Message); }
    }
}

class MainWindow : Form
{
    static readonly Color Background = Color.FromArgb(20, 24, 32), Panel = Color.FromArgb(32, 38, 50), TextColor = Color.White,
        Red = Color.FromArgb(255, 120, 105), Green = Color.FromArgb(90, 215, 135), Soft = Color.FromArgb(178, 187, 204), Blue = Color.FromArgb(0, 120, 215);
    readonly Controller m_control;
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
    Phase m_last = Phase.Off;
    int m_step = -1;              // last replug step announced

    public MainWindow(Controller control)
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
        BackColor = Background;
        ForeColor = TextColor;
        Font = new Font("Segoe UI", 10);
        DoubleBuffered = true;
        Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);

        m_title.SetBounds(20, 128, 480, 38);
        m_title.Font = new Font("Segoe UI Semibold", 17);
        m_title.TextAlign = ContentAlignment.MiddleCenter;
        m_detail.SetBounds(30, 168, 460, 62);
        m_detail.ForeColor = Soft;
        m_detail.TextAlign = ContentAlignment.TopCenter;
        m_main.SetBounds(150, 262, 220, 46);
        m_main.FlatStyle = FlatStyle.Flat;
        m_main.FlatAppearance.BorderSize = 0;
        m_main.ForeColor = TextColor;
        m_main.Font = new Font("Segoe UI Semibold", 11);
        m_main.Click += delegate { Toggle(); };
        m_auto.SetBounds(24, 368, 480, 26);
        m_auto.ForeColor = Soft;
        m_auto.Checked = !File.Exists(Paths.DataFile("no-apagar-solo"));
        m_control.AutoOff = m_auto.Checked;
        m_auto.CheckedChanged += delegate
        {
            m_control.AutoOff = m_auto.Checked;
            if (m_auto.Checked) File.Delete(Paths.DataFile("no-apagar-solo")); else File.WriteAllText(Paths.DataFile("no-apagar-solo"), "");
        };
        m_usb.SetBounds(110, 326, 300, 28);
        m_usb.DropDownStyle = ComboBoxStyle.DropDownList;
        m_usb.FlatStyle = FlatStyle.Flat;
        m_usb.BackColor = Panel;
        m_usb.ForeColor = TextColor;
        m_usb.DrawMode = DrawMode.OwnerDrawFixed;
        m_usb.DrawItem += delegate(object o, DrawItemEventArgs e)
        {
            using (var b = new SolidBrush((e.State & DrawItemState.Selected) != 0 && m_usb.DroppedDown ? Blue : Panel)) e.Graphics.FillRectangle(b, e.Bounds);
            if (e.Index >= 0) TextRenderer.DrawText(e.Graphics, m_usb.Items[e.Index].ToString(), m_usb.Font, e.Bounds, m_usb.Enabled ? TextColor : Soft, TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis);
        };
        m_usb.SelectedIndexChanged += delegate
        {
            var a = m_usb.SelectedItem as Adapter;
            if (!m_filling && a != null) File.WriteAllText(Paths.DataFile("adaptador.txt"), a.Id);
        };
        AddLink(m_pair, 24, delegate { if (m_control.Phase == Phase.Pairing) m_control.TurnOff(); else Pairing(); });
        AddLink(m_logs, 380, delegate { Process.Start("explorer.exe", "\"" + Paths.Data + "\""); });
        AddLink(m_language, 380, delegate { T.Spanish = !T.Spanish; T.Save(Paths.Data); Translate(); });
        m_language.Top = 6;
        m_language.TextAlign = ContentAlignment.MiddleRight;
        m_pair.TextAlign = ContentAlignment.MiddleLeft;
        m_logs.TextAlign = ContentAlignment.MiddleRight;
        Controls.AddRange(new Control[] { m_title, m_detail, m_main, m_usb, m_auto, m_pair, m_logs, m_language });
        ResumeLayout(false);
        PerformAutoScale();

        var menu = new ContextMenuStrip();
        m_tray_open.Click += delegate { BringUp(); };
        menu.Items.Add(m_tray_open);
        m_tray_main.Click += delegate { Toggle(); };
        menu.Items.Add(m_tray_main);
        m_tray_exit.Click += delegate { Quit(); };
        menu.Items.Add(m_tray_exit);
        m_tray.Icon = Icon;
        m_tray.Text = "Padghost";
        m_tray.ContextMenuStrip = menu;
        m_tray.DoubleClick += delegate { BringUp(); };
        m_control.Changed += delegate { if (IsHandleCreated && !IsDisposed) try { BeginInvoke((Action)Redraw); } catch (InvalidOperationException) { } };
        // The language can also be changed from the GamePad menu.
        var watch = new System.Windows.Forms.Timer { Interval = 1000 };
        watch.Tick += delegate { if (T.Read(Paths.Data)) Translate(); };
        watch.Start();
        Translate();
    }
    void Translate()
    {
        m_auto.Text = T.X("Turn everything off if the GamePad is off for 5 minutes", "Apagarlo todo si el mando lleva 5 minutos apagado");
        m_logs.Text = T.X("Open logs", "Abrir registros");
        m_language.Text = T.X("Español", "English");
        m_tray_open.Text = T.X("Open", "Abrir");
        m_tray_exit.Text = T.X("Exit", "Salir");
        Redraw();
    }
    void AddLink(LinkLabel l, int x, Action click)
    {
        l.SetBounds(x, 400, x > 200 ? 116 : 250, 24);
        l.LinkColor = l.ActiveLinkColor = Color.FromArgb(110, 180, 245);
        l.LinkBehavior = LinkBehavior.HoverUnderline;
        l.LinkClicked += delegate { click(); };
    }
    // Looks for adapters without blocking the window; also when a USB device is plugged in or removed.
    public void FindAdapters()
    {
        int turn = ++m_searching;
        new Thread(delegate()
        {
            Thread.Sleep(turn == 1 ? 0 : 700);
            if (turn != m_searching) return;
            List<Adapter> all;
            try { all = Adapter.All(); } catch (Exception e) { Paths.Log(e.Message); return; }
            string saved = Paths.Read("adaptador.txt").Trim();
            try { BeginInvoke((Action)delegate { FillList(all, saved); }); } catch (InvalidOperationException) { }
        }) { IsBackground = true }.Start();
    }
    void FillList(List<Adapter> all, string saved)
    {
        m_filling = true;
        m_usb.Items.Clear();
        foreach (var a in all) m_usb.Items.Add(a);
        if (all.Count == 0) m_usb.Items.Add(T.X("No compatible adapter", "Ningún adaptador compatible"));
        int i = all.FindIndex(delegate(Adapter a) { return a.Id == saved; });
        m_usb.SelectedIndex = Math.Max(0, i);
        m_filling = false;
    }
    protected override void WndProc(ref Message m)
    {
        base.WndProc(ref m);
        if (m.Msg == 0x219 && m_searching > 0) FindAdapters(); // WM_DEVICECHANGE
    }
    // A new adapter we haven't tested: warn once.
    bool CanStart()
    {
        var a = m_usb.SelectedItem as Adapter;
        if (a == null || a.Id == Adapter.Tested || Paths.Read("aceptados.txt").Contains(a.Id)) return true;
        if (MessageBox.Show(this, a.Name + T.X(" should work, but it hasn't been tested yet.\n\nWhile the GamePad uses it, Windows can't use it for internet.\n\nContinue?", " debería funcionar, pero todavía no lo hemos probado.\n\nMientras lo uses con el GamePad, Windows no podrá usarlo para internet.\n\n¿Quieres seguir?"),
            "Padghost", MessageBoxButtons.YesNo, MessageBoxIcon.Information) != DialogResult.Yes) return false;
        File.AppendAllText(Paths.DataFile("aceptados.txt"), a.Id + "\n");
        return true;
    }
    public void ShowTray() { m_tray.Visible = true; }
    void Toggle()
    {
        if (m_control.Phase == Phase.Stopping) return;
        if (m_control.Active) m_control.TurnOff(); else if (CanStart()) m_control.TurnOn(m_control.Phase == Phase.Error && m_control.Retry);
    }
    void Pairing()
    {
        if (Controller.Paired && MessageBox.Show(this, T.X("Pair another GamePad, or this one again if it won't connect.\n\nOnly one GamePad is saved at a time. If you cancel, the current one is kept.\n\nTurn the GamePad off first. Continue?", "Empareja otro mando, o este mismo si no conecta.\n\nSolo se guarda un mando a la vez. Si cancelas, se conserva el actual.\n\nApaga antes el mando. ¿Seguimos?"), "Padghost",
            MessageBoxButtons.YesNo, MessageBoxIcon.Question, MessageBoxDefaultButton.Button2) != DialogResult.Yes) return;
        if (m_control.Active) { if (m_control.Phase == Phase.Waiting || m_control.Phase == Phase.Connected) m_control.PairAgain(); return; }
        if (!CanStart()) return;
        m_control.TurnOn(true);
    }
    public void BringUp()
    {
        Show();
        WindowState = FormWindowState.Normal;
        Activate();
    }
    public void Shutdown() { Quit(); }
    void Quit()
    {
        if (m_exit) return;
        m_exit = true;
        m_control.TurnOff();
        Redraw();
        var t = new System.Windows.Forms.Timer { Interval = 200 };
        t.Tick += delegate { if (!m_control.Active) { t.Stop(); m_tray.Visible = false; Application.Exit(); } };
        t.Start();
    }
    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        if (e.CloseReason == CloseReason.UserClosing && !m_exit)
        {
            e.Cancel = true;
            if (!m_control.Active) { Quit(); return; }
            Hide(); // running: stays next to the clock
            if (!m_told) { m_told = true; m_tray.ShowBalloonTip(4000, T.X("Padghost is still on", "Padghost sigue encendido"), T.X("It's next to the clock. Right-click it to turn it off or exit.", "Está junto al reloj. Clic derecho para apagarlo o salir."), ToolTipIcon.Info); }
        }
        else if (e.CloseReason == CloseReason.WindowsShutDown) { m_control.TurnOff(); m_control.WaitFor(4000); }
        base.OnFormClosing(e);
    }
    void Redraw()
    {
        Phase f = m_control.Phase;
        string[] titles = T.Spanish
            ? new[] { "Apagado", "Espera: NO enciendas el mando", "Enciende el mando AHORA", "Empareja el mando", "GamePad conectado", "Apagando...", "No se ha podido encender", "Reenchufa el adaptador" }
            : new[] { "Off", "Wait: DON'T turn on the GamePad", "Turn on the GamePad NOW", "Pair your GamePad", "GamePad connected", "Turning off...", "It couldn't start", "Replug the WiFi adapter" };
        m_title.Text = titles[(int)f];
        int step = f == Phase.Replug ? m_control.Guide.Step : -1;
        if (step >= 0) m_title.Text = step == ReplugGuide.Remove ? T.X("UNPLUG the WiFi adapter", "QUITA el adaptador WiFi") : step == ReplugGuide.Countdown ? T.X("Wait ", "Espera ") + m_control.Guide.SecondsLeft + "..."
            : step == ReplugGuide.PlugIn ? T.X("PLUG IT BACK IN now", "PONLO otra vez AHORA") : T.X("Done, don't touch it", "Listo, no lo toques");
        m_title.ForeColor = step >= ReplugGuide.PlugIn ? Green : f == Phase.Starting || f == Phase.Replug || f == Phase.Error ? Red : f == Phase.Waiting || f == Phase.Connected ? Green : TextColor;
        m_detail.Text = f == Phase.Starting ? m_control.Detail + T.X("\nIt takes about a minute. I'll tell you when.", "\nTarda un minuto más o menos. Te aviso cuando puedas.")
            : f == Phase.Off && m_control.Detail == "" ? T.X("Leave the GamePad off and press Start.", "Deja el mando apagado y pulsa Empezar.") : m_control.Detail;
        bool busy = f == Phase.Stopping || m_exit, on = f != Phase.Off && f != Phase.Error;
        m_main.Text = busy ? T.X("Turning off...", "Apagando...") : f == Phase.Starting || f == Phase.Replug ? T.X("Cancel", "Cancelar") : on ? T.X("Turn off", "Apagar") : f == Phase.Error ? T.X("Try again", "Probar otra vez") : T.X("Start", "Empezar");
        m_main.Enabled = !busy;
        m_main.BackColor = on ? Panel : Blue;
        m_main.Visible = f != Phase.Pairing;
        m_usb.Enabled = !on && !busy;
        m_pair.Visible = !busy && (!on || f == Phase.Pairing || f == Phase.Waiting || f == Phase.Connected);
        m_pair.Text = f == Phase.Pairing ? T.X("Cancel", "Cancelar") : f == Phase.Waiting ? T.X("Not connecting? Pair it again", "¿No conecta? Empareja otra vez")
            : f == Phase.Connected ? T.X("Pair another GamePad", "Emparejar otro mando") : T.X("Pair a GamePad", "Emparejar un mando");
        m_tray_main.Text = m_main.Text;
        m_tray_main.Enabled = !busy;
        string tip = "Padghost: " + m_title.Text.TrimEnd('.');
        m_tray.Text = tip.Length > 63 ? tip.Substring(0, 63) : tip;
        if (f != m_last && f == Phase.Waiting && m_last == Phase.Starting)
        {   // make it noticeable that it's ready: sound and notice, even if the window is hidden
            System.Media.SystemSounds.Exclamation.Play();
            if (!Visible || ActiveForm != this) m_tray.ShowBalloonTip(8000, m_title.Text, m_control.Detail, ToolTipIcon.Info);
        }
        if (step != m_step)
        {   // the user has to get up and touch the USB: the window comes to the front and beeps on every change
            if (step >= 0 && !m_exit)
            {
                if (!Visible) Show();
                if (WindowState == FormWindowState.Minimized) WindowState = FormWindowState.Normal;
                TopMost = true;
                if (step == ReplugGuide.Remove) System.Media.SystemSounds.Hand.Play(); else if (step == ReplugGuide.PlugIn) System.Media.SystemSounds.Exclamation.Play(); else if (step == ReplugGuide.Ready) System.Media.SystemSounds.Asterisk.Play();
            }
            else TopMost = false;
            m_step = step;
        }
        if (f != m_last && !Visible && f == Phase.Error) m_tray.ShowBalloonTip(5000, m_title.Text, m_control.Detail, ToolTipIcon.Warning);
        m_last = f;
        Invalidate();
    }
    protected override void OnPaint(PaintEventArgs e)
    {
        var g = e.Graphics;
        g.SmoothingMode = SmoothingMode.AntiAlias;
        float k = ClientSize.Width / 520f;
        g.ScaleTransform(k, k);
        Phase f = m_control.Phase;
        Color light = f == Phase.Connected || f == Phase.Waiting ? Color.FromArgb(40, 160, 90) : f == Phase.Starting || f == Phase.Replug || f == Phase.Error ? Color.FromArgb(205, 65, 55) :
            f == Phase.Pairing ? Color.FromArgb(0, 120, 215) : Color.FromArgb(90, 100, 120);
        if (f == Phase.Replug) { Usb(g, m_control.Guide.Step); return; }
        DrawGamePad(g, new RectangleF(185, 26, 150, 88), light);
        string sign = f == Phase.Starting ? T.X("WAIT", "ESPERA") : f == Phase.Waiting ? T.X("NOW", "AHORA") : f == Phase.Connected ? "OK" : "";
        if (sign != "")
            using (var font = new Font("Segoe UI", 19, FontStyle.Bold, GraphicsUnit.Pixel))
            using (var center = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center, FormatFlags = StringFormatFlags.NoWrap })
                g.DrawString(sign, font, Brushes.White, new RectangleF(215, 40, 90, 56), center);
        if (f == Phase.Starting)
        {
            using (var b = new SolidBrush(Panel)) g.FillRectangle(b, 110, 236, 300, 6);
            using (var b = new SolidBrush(Blue)) g.FillRectangle(b, 110, 236, 3f * m_control.Step, 6);
        }
        int[] code = m_control.Code;
        if (f == Phase.Pairing && code != null)
            for (int i = 0; i < 4; ++i)
            {
                var r = new RectangleF(94 + i * 86, 232, 74, 74);
                using (var b = new SolidBrush(Panel)) g.FillRectangle(b, r);
                bool red = code[i] == 1 || code[i] == 2;
                using (var b = new SolidBrush(red ? Color.FromArgb(255, 105, 95) : TextColor))
                using (var font = new Font("Segoe UI Symbol", 40, GraphicsUnit.Pixel))
                using (var center = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
                    g.DrawString("\u2660\u2665\u2666\u2663".Substring(code[i], 1), font, b, r, center);
            }
    }
    // The adapter, the port and the arrow for what to do next; below, the three steps.
    void Usb(Graphics g, int step)
    {
        Color now = step >= ReplugGuide.PlugIn ? Color.FromArgb(40, 160, 90) : Color.FromArgb(205, 65, 55), metal = Color.FromArgb(178, 187, 204);
        float x = step == ReplugGuide.Remove ? 232 : step == ReplugGuide.Ready ? 204 : 262; // on the right, outside the port
        using (var b = new SolidBrush(metal)) g.FillRectangle(b, x, 57, 34, 26);
        using (var b = new SolidBrush(Background)) { g.FillRectangle(b, x + 8, 63, 6, 5); g.FillRectangle(b, x + 8, 72, 6, 5); }
        using (var b = new SolidBrush(Color.FromArgb(230, 234, 242))) g.FillRectangle(b, x + 34, 48, 78, 44);
        using (var b = new SolidBrush(now)) g.FillEllipse(b, x + 90, 64, 12, 12);
        using (var b = new SolidBrush(Panel)) g.FillRectangle(b, 130, 30, 76, 80);
        using (var p = new Pen(metal, 3)) g.DrawRectangle(p, 130, 30, 76, 80);
        using (var b = new SolidBrush(Background)) g.FillRectangle(b, 194, 53, 14, 34);
        if (step == ReplugGuide.Remove || step == ReplugGuide.PlugIn)
        {
            float a = step == ReplugGuide.Remove ? 298 : 350, z = step == ReplugGuide.Remove ? 350 : 298, back = a < z ? -12 : 12;
            using (var p = new Pen(now, 7) { StartCap = LineCap.Round, EndCap = LineCap.Round, LineJoin = LineJoin.Round })
            {
                g.DrawLine(p, a, 28, z, 28);
                g.DrawLines(p, new[] { new PointF(z + back, 16), new PointF(z, 28), new PointF(z + back, 40) });
            }
        }
        string[] names = T.Spanish ? new[] { "1  Quitar", "2  Esperar", "3  Poner" } : new[] { "1  Unplug", "2  Wait", "3  Plug in" };
        using (var center = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
        using (var font = new Font("Segoe UI Semibold", 13, GraphicsUnit.Pixel))
            for (int i = 0; i < 3; ++i)
            {
                var r = new RectangleF(110 + i * 102, 228, 96, 26);
                using (var b = new SolidBrush(i < step ? Color.FromArgb(40, 160, 90) : i == step ? now : Panel)) g.FillRectangle(b, r);
                using (var b = new SolidBrush(i <= step ? TextColor : Soft)) g.DrawString(names[i], font, b, r, center);
            }
    }
    // Our own drawing of a controller with a screen; the screen colour shows the state.
    public static void DrawGamePad(Graphics g, RectangleF r, Color light)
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
    // To check how it looks without starting anything.
    public static void Screenshots(string dir)
    {
        var c = new Controller();
        var w = new MainWindow(c);
        w.CreateControl();
        w.FillList(Adapter.Read("{\"Devices\":[{\"BusId\":\"4-14\",\"InstanceId\":\"USB\\\\VID_2001&PID_332A\\\\1\",\"Description\":\"D-Link\",\"PersistedGuid\":null,\"ClientIPAddress\":null}]}"), "");
        var states = new[] { Phase.Off, Phase.Starting, Phase.Pairing, Phase.Connected, Phase.Error, Phase.Waiting, Phase.Replug, Phase.Connected, Phase.Pairing };
        var texts = new[] { "", T.X("Turning on the antenna...", "Encendiendo la antena..."), Controller.SymbolsText,
            Controller.HowToMenu, T.X("The adapter is in CD mode. Eject its CD drive in File Explorer and try again.", "El adaptador está en modo CD. Expulsa su unidad de CD en el Explorador de archivos y prueba otra vez."),
            T.X("Press its POWER button once and wait a few seconds.", "Pulsa una vez su botón POWER y espera unos segundos."), Controller.ReplugText, Controller.StayCalmText, Controller.StayCalmText };
        for (int i = 0; i < states.Length; ++i)
        {
            c.Phase = states[i]; c.Detail = texts[i]; c.Step = 50; c.Code = i == 8 ? null : new[] { 0, 1, 2, 3 };
            w.Redraw();
            c.Guide.Step = 0;
            using (var b = new Bitmap(w.Width, w.Height)) { w.Show(); Application.DoEvents(); w.DrawToBitmap(b, new Rectangle(Point.Empty, w.Size)); b.Save(Path.Combine(dir, "app" + i + ".png")); }
        }
        var first = new[] { Controller.ReplugText, Controller.ReplugAgainText, Controller.ReplugPairedText };
        for (int i = 0; i < 6; ++i)
        {
            c.Phase = Phase.Replug; c.Guide.Step = i < 4 ? i : 0; c.Detail = Controller.GuideText(c.Guide.Step, first[i < 4 ? 0 : i - 3]);
            w.Redraw();
            using (var b = new Bitmap(w.Width, w.Height)) { Application.DoEvents(); w.DrawToBitmap(b, new Rectangle(Point.Empty, w.Size)); b.Save(Path.Combine(dir, "usb" + i + ".png")); }
        }
    }
}

static class Program
{
    [STAThread]
    static void Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Directory.CreateDirectory(Paths.Data);
        T.Read(Paths.Data);
        if (args.Length == 2 && args[0] == "--screenshots") { MainWindow.Screenshots(args[1]); return; }
        if (args.Length == 3 && args[0] == "--read") { var o = new StringBuilder(); foreach (var a in Adapter.Read(File.ReadAllText(args[1]))) o.AppendLine(a.Port + " | " + a.Id + " | " + a.Driver + " | " + a.Family + " | " + a); File.WriteAllText(args[2], o.ToString()); return; }
        bool first;
        using (var show = new EventWaitHandle(false, EventResetMode.AutoReset, "Padghost.Mostrar"))
        using (var quit = new EventWaitHandle(false, EventResetMode.AutoReset, "Padghost.Salir"))
        using (var sleep = new EventWaitHandle(false, EventResetMode.AutoReset, "Padghost.Suspender"))
        using (new Mutex(true, "Padghost.Unica", out first))
        {
            if (args.Length == 1 && args[0] == "--salir") { if (!first) quit.Set(); return; }
            if (!first) { show.Set(); return; } // it was already open: show that one
            try { if (new FileInfo(Paths.DataFile("app.log")).Length > 1000000) File.Delete(Paths.DataFile("app.log")); } catch (IOException) { }
            bool suspend = false;
            var control = new Controller();
            var window = new MainWindow(control);
            window.ShowTray();
            var handle = window.Handle;
            new Thread(delegate()
            {
                while (true)
                {
                    int which = WaitHandle.WaitAny(new WaitHandle[] { show, quit, sleep });
                    if (which == 2) suspend = true; // turn everything off first: the adapter doesn't survive sleep
                    try { window.BeginInvoke(which == 0 ? (Action)window.BringUp : (Action)delegate { window.Shutdown(); }); } catch (InvalidOperationException) { return; }
                }
            }) { IsBackground = true }.Start();
            window.Show();
            window.FindAdapters();
            if (Controller.Paired) control.TurnOn(false); // double click and done
            Application.Run();
            if (suspend) Application.SetSuspendState(PowerState.Suspend, false, false);
        }
    }
}
