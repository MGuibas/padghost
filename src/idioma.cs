// Idioma de los textos: ingles o espanol. Se guarda en datos\idioma.txt, que tambien lee el menu del GamePad.
using System;
using System.IO;

static class T
{
    public static bool Es;
    public static string X(string english, string spanish) { return Es ? spanish : english; }
    public static bool Leer(string folder) // true si ha cambiado
    {
        bool before = Es;
        try { Es = File.ReadAllText(Path.Combine(folder, "idioma.txt")).Trim() == "es"; }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
        return Es != before;
    }
    public static void Guardar(string folder)
    {
        Directory.CreateDirectory(folder);
        File.WriteAllText(Path.Combine(folder, "idioma.txt"), Es ? "es" : "en");
    }
}
