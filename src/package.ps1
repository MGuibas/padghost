# Packs the app in a zip and builds the single-file installer. Run build.bat and build-app.bat first.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$zip = Join-Path $PSScriptRoot 'app.zip'
# Closed list: nothing from "datos" (user data) and no logs can end up inside.
$files = 'Padghost.exe', 'README.md', 'README.es.md', 'logo\padghost.png', 'motor\PadghostEngine.exe', 'motor\UsbPuente.exe', 'motor\PadghostCamara.dll', 'motor\diagnostico.sh', 'motor\reloj.py', 'motor\espera.i420.gz', 'motor\adaptadores.txt',
    'pantalla\instalar.ps1', 'pantalla\vdd_settings.xml', 'licencias\ViGEmClient.txt', 'licencias\libbarista.txt'
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
if (Test-Path $zip) { Remove-Item $zip }
$z = [IO.Compression.ZipFile]::Open($zip, 'Create')
try { foreach ($a in $files) { [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, (Join-Path $root $a), $a.Replace('\', '/')) } } finally { $z.Dispose() }
Push-Location $PSScriptRoot
try {
    & "$env:windir\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /codepage:65001 /optimize /target:winexe /platform:x64 /win32icon:app.ico /win32manifest:app.manifest `
        /resource:app.zip,app.zip "/out:..\Padghost Setup.exe" /r:System.dll,System.Core.dll,System.Drawing.dll,System.Windows.Forms.dll,System.IO.Compression.dll,System.IO.Compression.FileSystem.dll installer.cs language.cs
    if ($LASTEXITCODE) { throw 'The installer could not be built.' }
} finally { Pop-Location; Remove-Item $zip }
