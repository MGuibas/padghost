// Language of the texts: English or Spanish. Saved in datos\idioma.txt, which the GamePad menu also reads.
using System;
using System.IO;

static class T
{
    public static bool Spanish;
    public static string X(string english, string spanish) { return Spanish ? spanish : english; }
    public static bool Read(string folder) // true if it changed
    {
        bool before = Spanish;
        try { Spanish = File.ReadAllText(Path.Combine(folder, "idioma.txt")).Trim() == "es"; }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
        return Spanish != before;
    }
    public static void Save(string folder)
    {
        Directory.CreateDirectory(folder);
        File.WriteAllText(Path.Combine(folder, "idioma.txt"), Spanish ? "es" : "en");
    }
}
