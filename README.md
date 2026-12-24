<p align="center"><img src="logo/padghost.png" width="180" alt="Padghost"></p>

# Padghost

[Español](README.es.md)

Use your Wii U GamePad as a screen, mouse, keyboard, Xbox controller and webcam for your Windows PC. No console needed.

> A fan project, not affiliated with Nintendo. Based on [Barista](https://github.com/ProjectBarista/Barista). Early days: it has only been used on one PC, with one GamePad and one adapter.

## What you need

- 64-bit Windows 11 with virtualization enabled in the BIOS, and about 3 GB of free memory.
- A Wii U GamePad. The console is not needed.
- A 5 GHz **USB** WiFi adapter (see below). It is needed even if your PC already has WiFi: internal cards (laptops and desktops) can't be lent to the Linux system inside Padghost, only USB devices can. Your built-in WiFi or cable keeps giving you internet.

## Adapters

| Chip | Examples | Status |
|---|---|---|
| RTL8851BU | D-Link AX9U | **Tested with this app** |
| RTL8821AU | TP-Link Archer T2U Nano (`2357:011e`) | Tested by Barista on Windows. Not with this app |
| RTL8811AU, 8812AU, 8814AU, 8821CU, 8812BU, 8852BU, 8852CU, MT7610U | TP-Link TX1800U Nano, TXE70UH, T3U Plus | Work on Linux according to [Vanilla](https://github.com/vanilla-wiiu/vanilla/wiki/Wireless-Compatibility). Untested here |
| RTL8822CU, 8852AU, MT7612U, MT7663U, MT7921U, MT7925U | | Recognized, untested. There are reports of dropouts with the MT7612U |

The full list of USB IDs is in `motor/adaptadores.txt`. It includes many old models (`rt2800usb`) that only have 2.4 GHz and won't work: the app detects this and tells you.

The same model can have different chips depending on its version. If you try one, tell us the ID shown in `datos/app.log` and how it went.

## Install

1. Open `Padghost Setup.exe` and press **Install**. Windows asks for permission once.
2. If it asks for a restart, restart: setup continues by itself.

There is nothing else to install. Setup checks what you have and prepares the rest without opening other windows:

- **[Barista](https://github.com/ProjectBarista/Barista) 0.2.110**, which this project is based on: its Linux system creates the GamePad's network and talks to it. Setup runs its official installer silently, and its own script to prepare Linux. It downloads about 1 GB and needs 7 GB free while installing.
- **[usbipd-win](https://github.com/dorssel/usbipd-win)**, which comes with Barista.
- **Windows Hypervisor Platform**, if it is turned off.
- Optional: **[ViGEmBus](https://github.com/nefarius/ViGEmBus)** (Xbox controller) and **[Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)** (own screen).
- **USB priority**: Windows gives usbipd high priority, so heavy games that fill the processor don't cut the GamePad off.
- Optional: the **webcam**, so other programs can use the GamePad's camera.

Other programs are downloaded from their official pages and checked against its SHA-256 hash.

The installer is not signed, so Windows may show a warning. To update, open the new installer: your pairing is kept. To remove the app, use Settings > Apps; the webcam and the USB priority go with it. The other programs are removed separately; for the virtual screen, run `pantalla\instalar.ps1 -Remove` as administrator.

## Use

1. Open **Padghost**. The first time with each adapter, Windows asks for administrator permission.
2. Press **Pair a GamePad**, press the red SYNC button on the GamePad and tap the symbols shown. The GamePad may say it couldn't connect: wait about 10 seconds and it connects by itself.
3. From then on, open the app with the GamePad **off**, and turn it on when the app tells you.

If the WiFi adapter gets stuck, the app comes to the front and guides you step by step: unplug it, wait 3 seconds and plug it back in. It then continues by itself.

To pair another GamePad, or the same one again if it won't connect, use the same link at the bottom left, even while everything is on. Only one GamePad is saved at a time; if you cancel, the current one is kept.

On the GamePad, press **HOME** for the menu: mouse or Xbox controller, Steam, typing, close window, PC volume, Start menu, open windows, switching monitor, camera, settings (language, resolution, quality, sharpness, 60 or 30 FPS, pointer, vibration, connection alerts and Barista's own menu for the brightness) and turning off Padghost or the PC. If HOME can't be used with your Barista version, press **+ and −** together.

If you close the window while it is on, it stays next to the clock. When you turn off the GamePad, your monitors go back to normal after 20 seconds and, if the option is checked, everything turns off after 5 minutes.

**Heavy games.** If a game doesn't reach 60 FPS, try *Picture: steady 30 FPS* in the settings. *Save for* keeps the current settings only for the program in front, and applies them whenever you open it.

**Camera.** Press HOME > *Turn camera on*. It opens in a window on the PC and also works as a webcam called *Padghost* in Discord, OBS and others, one program at a time and without sound. It always starts off, only the GamePad can turn it on, and the video never leaves your PC unless a program you open sends it.

## How it works

- `Padghost.exe` (`src/app.cs`): the window. It starts Barista's virtual machine, without changing its installation, and watches the GamePad connection.
- `motor\UsbPuente.exe` (`src/usb.cpp`): passes the adapter to the virtual machine and fixes transfers that are multiples of 512 bytes, which froze it ([usbipd-win #924](https://github.com/dorssel/usbipd-win/issues/924)).
- `motor\PadghostEngine.exe` (`src/main.cpp`): sends picture and sound, and receives buttons, touch and camera.
- `motor\PadghostCamara.dll` (`src/webcam.cpp`): the webcam. Windows loads it when a program opens the camera.

## Build

`src\build-app.bat` builds the window with nothing to install. `src\build.bat` builds the two engine programs and the webcam, and needs Visual Studio 2022 with C++. Then `src\package.ps1` creates the installer.

## Limits

- Administrator prompts and the lock screen are not visible on the GamePad.
- The network uses channel 149 (5 GHz), or 36 if your country doesn't allow 149. Channel 36 hasn't been tested with a GamePad.
- While in use, Windows can't use that adapter for internet.

## License

[GPL v2](LICENSE), the same as Barista.

## Third-party components

- [libbarista](https://github.com/ProjectBarista/libbarista), 0BSD license (`src/libbarista`).
- [ViGEmClient](https://github.com/nefarius/ViGEmClient), MIT license (`src/vigem`), with a small change for ViGEmBus 1.17.

Barista, usbipd-win, ViGEmBus and Virtual Display Driver are not included: they are installed separately, under their own licenses.

`datos\` stores your GamePad's keys. Don't share it.

---

The ghost dog is Casper, my dog.
