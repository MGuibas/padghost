<p align="center"><img src="logo/padghost.png" width="180" alt="Padghost"></p>

# Padghost

[English](README.md)

Usa el GamePad de Wii U como pantalla, ratón, teclado, mando de Xbox y webcam de tu PC con Windows, sin la consola.

> Proyecto de aficionados, sin relación con Nintendo. En pruebas: solo se ha usado en un PC, con un mando y un adaptador.

## Qué necesitas

- Windows 11 de 64 bits, con la virtualización activada en la BIOS, y unos 3 GB de memoria libres.
- Un GamePad de Wii U. La consola no hace falta.
- Un adaptador WiFi **USB** de 5 GHz (ver la lista). Hace falta aunque tu PC ya tenga WiFi: las tarjetas internas (de portátil o de torre) no se le pueden prestar al Linux que lleva Padghost, solo los aparatos USB. Tu WiFi interno o el cable siguen dando internet.

## Adaptadores

| Chip | Ejemplos | Estado |
|---|---|---|
| RTL8851BU | D-Link AX9U | **Probado con esta app** |
| RTL8821AU | TP-Link Archer T2U Nano (`2357:011e`) | Probado por Barista en Windows. Con esta app, no |
| RTL8811AU, 8812AU, 8814AU, 8821CU, 8812BU, 8852BU, 8852CU, MT7610U | TP-Link TX1800U Nano, TXE70UH, T3U Plus | Funcionan en Linux según [Vanilla](https://github.com/vanilla-wiiu/vanilla/wiki/Wireless-Compatibility). Aquí, sin probar |
| RTL8822CU, 8852AU, MT7612U, MT7663U, MT7921U, MT7925U | | Reconocidos, sin probar. Con el MT7612U hay informes de cortes |

La lista completa por identificador USB está en `motor/adaptadores.txt`. Incluye muchos modelos antiguos (`rt2800usb`) que solo tienen 2,4 GHz y no sirven: la app lo detecta y avisa.

Un mismo modelo puede llevar chips distintos según la versión. Si pruebas uno, cuéntanos el identificador que sale en `datos/app.log` y si va bien.

## Instalar

1. Abre `Padghost Setup.exe` y pulsa **Instalar**. Windows pide permiso una vez.
2. Si pide reiniciar, reinicia: la instalación sigue sola al volver.

No hay que instalar nada más. El instalador mira qué tienes y prepara el resto sin abrir otras ventanas:

- **[Barista](https://github.com/ProjectBarista/Barista) 0.2.110**, en el que se basa este proyecto: su Linux crea la red del mando y habla con él. Se usa su instalador oficial en modo silencioso y su propio script para preparar Linux. Descarga cerca de 1 GB y necesita 7 GB libres mientras se instala.
- **[usbipd-win](https://github.com/dorssel/usbipd-win)**, que viene con Barista.
- **Plataforma de hipervisor de Windows**, si está desactivada.
- Opcional: **[ViGEmBus](https://github.com/nefarius/ViGEmBus)** (mando de Xbox) y **[Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)** (pantalla propia).
- **Prioridad del USB**: Windows da prioridad alta a usbipd, para que los juegos pesados que llenan el procesador no corten el mando.
- Opcional: la **webcam**, para usar la cámara del mando en otros programas.

Los programas de otros se descargan de sus páginas oficiales y se comprueba con su huella SHA-256.

El instalador no está firmado, así que Windows puede mostrar un aviso. Para actualizar, abre el instalador nuevo: el emparejamiento se conserva. Para quitar la app, usa Configuración > Aplicaciones; la webcam y la prioridad del USB se quitan con ella. Los demás programas se quitan aparte; la pantalla virtual, con `pantalla\instalar.ps1 -Remove` como administrador.

## Uso

1. Abre **Padghost**. La primera vez con cada adaptador, Windows pide permiso de administrador.
2. Pulsa **Emparejar un mando**, pulsa el botón rojo SYNC del GamePad y toca los símbolos que salen. El mando puede decir que no se ha conectado: espera unos 10 segundos y conecta solo.
3. Las siguientes veces abre la app con el GamePad **apagado** y enciéndelo cuando te lo diga.

Si el adaptador WiFi se bloquea, la app se pone delante y te guía paso a paso: quitarlo, esperar 3 segundos y volver a ponerlo. Después sigue sola.

Para emparejar otro mando, o el mismo si no conecta, usa el enlace de abajo a la izquierda, también con todo encendido. Solo se guarda un mando a la vez; si cancelas, se conserva el actual.

En el mando, **HOME** abre el menú: ratón o mando de Xbox, Steam, escribir, cerrar ventana, volumen del PC, menú Inicio, ventanas abiertas, ver otro monitor, cámara, ajustes (idioma, resolución, calidad, nitidez, 60 o 30 FPS, puntero, vibración, avisos de conexión y el menú de Barista para el brillo) y apagar Padghost o suspender el PC. Si HOME no se puede usar con tu versión de Barista, pulsa **+ y −** a la vez.

Si cierras la ventana mientras está encendida, sigue junto al reloj. Al apagar el GamePad, tus monitores vuelven a su sitio a los 20 segundos y, si está marcada la opción, todo se apaga a los 5 minutos.

**Juegos pesados.** Si un juego no llega a 60 FPS, prueba *Imagen: 30 FPS fijos* en los ajustes. *Guardar para* conserva los ajustes de ese momento solo para el programa que tienes delante y los pone cada vez que lo abres.

**Cámara.** Pulsa HOME > *Encender la cámara*. Se abre en una ventana del PC y también funciona como una webcam llamada *Padghost* en Discord, OBS y otros, en un programa a la vez y sin sonido. Siempre empieza apagada, solo se enciende desde el mando y el vídeo no sale de tu PC si no lo envía un programa que abras tú.

## Cómo funciona

- `Padghost.exe` (`src/app.cs`): la ventana. Arranca la máquina virtual de Barista, sin modificar su instalación, y vigila si el mando está conectado.
- `motor\UsbPuente.exe` (`src/usb.cpp`): pasa el adaptador a la máquina virtual y corrige los envíos múltiplos de 512 bytes, que lo bloqueaban ([usbipd-win #924](https://github.com/dorssel/usbipd-win/issues/924)).
- `motor\PadghostEngine.exe` (`src/main.cpp`): envía la imagen y el sonido, y recibe los botones, el táctil y la cámara.
- `motor\PadghostCamara.dll` (`src/webcam.cpp`): la webcam. Windows la carga cuando un programa abre la cámara.

## Compilar

`src\build-app.bat` crea la ventana sin instalar nada. `src\build.bat` crea los dos programas del motor y la webcam, y necesita Visual Studio 2022 con C++. Después, `src\package.ps1` crea el instalador.

## Límites

- Los avisos de administrador y la pantalla de bloqueo no se ven en el mando.
- La red usa el canal 149 (5 GHz) o el 36 si tu país no permite el 149. El 36 no se ha probado con un mando.
- Mientras se usa, Windows no puede usar ese adaptador para internet.

## Licencia

[GPL v2](LICENSE), la misma que Barista.

## Componentes de otros

- [libbarista](https://github.com/ProjectBarista/libbarista), licencia 0BSD (`src/libbarista`).
- [ViGEmClient](https://github.com/nefarius/ViGEmClient), licencia MIT (`src/vigem`), con un cambio pequeño para la versión 1.17 de ViGEmBus.

Barista, usbipd-win, ViGEmBus y Virtual Display Driver no se incluyen: se instalan aparte, con sus propias licencias.

`datos\` guarda las claves de tu mando. No la compartas.

---

El perro fantasma es Casper, mi perro.
