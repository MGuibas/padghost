# Junta la app en un zip y crea el instalador de un solo archivo. Antes: compilar.bat y compilar-app.bat.
$ErrorActionPreference = 'Stop'
$raiz = Split-Path -Parent $PSScriptRoot
$zip = Join-Path $PSScriptRoot 'app.zip'
# Lista cerrada: nada de "datos" ni registros puede acabar dentro.
$archivos = 'Padghost.exe', 'README.md', 'README.es.md', 'logo\padghost.png', 'motor\PadghostEngine.exe', 'motor\UsbPuente.exe', 'motor\diagnostico.sh', 'motor\reloj.py', 'motor\espera.i420.gz', 'motor\adaptadores.txt',
    'pantalla\instalar.ps1', 'pantalla\vdd_settings.xml', 'licencias\ViGEmClient.txt', 'licencias\libbarista.txt'
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
if (Test-Path $zip) { Remove-Item $zip }
$z = [IO.Compression.ZipFile]::Open($zip, 'Create')
try { foreach ($a in $archivos) { [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, (Join-Path $raiz $a), $a.Replace('\', '/')) } } finally { $z.Dispose() }
Push-Location $PSScriptRoot
try {
    & "$env:windir\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /codepage:65001 /optimize /target:winexe /platform:x64 /win32icon:app.ico /win32manifest:app.manifest `
        /resource:app.zip,app.zip "/out:..\Padghost Setup.exe" /r:System.dll,System.Core.dll,System.Drawing.dll,System.Windows.Forms.dll,System.IO.Compression.dll,System.IO.Compression.FileSystem.dll instalador.cs idioma.cs
    if ($LASTEXITCODE) { throw 'No se ha podido compilar el instalador.' }
} finally { Pop-Location; Remove-Item $zip }
