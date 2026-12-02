# Remote Play for OBS Studio

Build from source
-------------------------
- Install Git, PowerShell 7, and MSYS2.
- Download or clone the plugin source.
- Open MSYS2 MINGW64 from the Start menu and paste this command:
```bash
pacman -S --needed mingw-w64-x86_64-{gcc,cmake,ninja,pkgconf,openssl,opus,libevent,json-c,miniupnpc,protobuf,python-protobuf}
```
- Open PowerShell 7 in the source folder and run this command. Replace C:\msys64 if you installed MSYS2 elsewhere:
```bash
.\scripts\build.ps1 -MsysRoot 'C:\msys64'
```

Install or remove
-------------------------
- Extract the plugins directory into %ProgramData%\obs-studio for an installed copy, or into the OBS root for a portable copy. The DLLs belong in plugins\obs-ps5-remoteplay.
- To uninstall, close OBS and remove only that plugin's directory. To remove stored credentials as well, delete its obs-ps5-remoteplay entries in Windows Credential Manager.

Pair and connect
-------------------------
- Enable Remote Play on the PS5 under Settings > System > Remote Play.
- In OBS, add a PlayStation Remote Play source.
- Click Sign in to PlayStation and sign in on the Sony page that opens in your browser.
- After signing in, stay on the page you land on, even if it looks blank or shows an error. Press Ctrl+L, then Ctrl+C to copy the address at the top of the browser.
- Go back to OBS, click Complete sign-in, press Ctrl+V, then click OK. Keep the copied address private.
- On your PS5, open Settings → System → Remote Play → Link Device. In OBS, click Pair console and enter the eight-digit code shown on your TV.
- Click Connect in OBS.

RTX enhancement
-------------------------
RTX enhancement is available but optional. Regular Remote Play works straight from the ZIP. To add RTX, download NVIDIA’s RTX Video SDK 1.1.0, follow the steps below:
- Download and unzip NVIDIA RTX Video SDK 1.1.0.
- Install Visual Studio with Desktop development with C++ and make sure cmake runs in PowerShell.
- Open PowerShell in the folder containing the plugin source. Replace C:\RTX-Video-SDK with the folder you unzipped, then run these commands:
```bash
$sdk = 'C:\RTX-Video-SDK'
cmake -S rtx -B build/rtx -G 'Visual Studio 18 2026' -A x64 "-DRTX_VIDEO_SDK=$sdk"
cmake --build build/rtx --config Release
```
- Restart OBS, open your PlayStation Remote Play source properties and choose Clean 1080p under RTX enhancement.

Controller
-------------------------
- Add a second PlayStation account to your PS5. OBS will use that account while you play on your usual one.
- In your OBS source, click Disconnect if you’re connected. Turn on Show advanced settings and type ps5-capture in the Credential profile box. This is just a name you choose in OBS.
- Follow the sign-in and pairing steps using the second account. On the PS5, switch to that account before opening Link Device.
- Alternatively, you can use your main PlayStation account to pair and connect OBS. Once OBS is connected, press the PS button on your controller and switch to a different local user on the PS5 to play.
- Click Connect in OBS. Then press the PS button on your controller to switch between accounts.

Third-party components
----------------------
The open-source plugin uses OBS Studio 33.0.3 and its supplied FFmpeg 8.1.2 binaries, which are already part of OBS. Chiaki-ng v1.10.1 and its pinned curl, gf-complete, Jerasure and nanopb submodules are built into the plugin. See the included license notices, including Chiaki's OpenSSL
exception. The MSYS2 support DLL notices are in the same directory.

- https://github.com/obsproject/obs-studio/tree/33.0.3
- https://github.com/obsproject/obs-deps/releases/tag/2026-10-23
- https://github.com/chiaki-ng/chiaki-ng/tree/v1.10.1
- https://ffmpeg.org/legal.html
