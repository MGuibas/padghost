@echo off
rem Compila la ventana con el compilador de C# que ya trae Windows.
setlocal
cd /d "%~dp0"
set CSC=%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe
set REFS=/r:System.dll,System.Core.dll,System.Drawing.dll,System.Windows.Forms.dll,System.Web.Extensions.dll
"%CSC%" /nologo /codepage:65001 /optimize /target:winexe /platform:x64 /win32icon:app.ico /win32manifest:app.manifest "/out:..\Padghost.exe" %REFS% app.cs idioma.cs
