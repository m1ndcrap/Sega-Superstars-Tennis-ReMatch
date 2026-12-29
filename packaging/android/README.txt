SST Rematch - Android

Needs: a 64-bit phone with Android 10 or newer, a Vulkan 1.3 graphics driver (the phone's own, or Mesa Turnip on Adreno phones, see below), and your own copy of the game files.

1. Install sst_rematch_android.apk and open the app once, so Android makes its folder (without the game files it stops with an error).
2. Connect the phone to a computer over USB (File transfer) and open Internal shared storage / Android / data / org.sstrematch.sst_rematch / files
3. Copy the game's files into a folder named "assets" there (the folder holding default.xex).
4. Open the app again.

Graphics driver (Adreno phones such as the Pixel 3):
The game's renderer needs Vulkan 1.3. When the phone's own driver lacks it, the app uses a Mesa Turnip driver (through adrenotools) if it has one: built into the APK, or put on the phone. To put one on the phone, copy an adrenotools driver package (a .zip with meta.json, e.g. from github.com/K11MCH1/AdrenoToolsDrivers or github.com/Weab-chan/freedreno_turnip-CI) into the gpu_driver folder next to assets, and restart the app. The newest file there is used. Mesa Turnip is the one to try first on older Adreno phones (Turnip_v26.0.0_R3_CB_Perf_Fix.zip from K11MCH1's releases on Adreno 6xx); a driver here takes precedence over the one built into the APK. The log says which driver draws ("[sst-gpu] Android: drawing with ...").
Settings (sst_rematch.toml in the app folder, [sst] section): android_gpu_driver = "auto" / "system" / "turnip", android_gpu_turbo = true (the GPU at its top clock: steadier, hotter).

Picture and speed: on its first start the app picks settings by the phone's processor. Settings > VIDEO > QUALITY PRESET changes them all at once: VERY LOW, LOW (720p, flat materials, simpler courts), MEDIUM (1080p, reflections), HIGH (as on the Xbox 360) and ULTRA. If matches are not smooth, pick the next lower one.

Controls: touch controls show while no controller is connected; Bluetooth and USB controllers work. The Back button acts as Esc (back in menus, pause in a match).

Everything the game writes stays in the app folder: settings (sst_settings.ini, sst_rematch.toml), saves, logs/ and cache/containers (shaders the phone met that weren't in the APK's packs: send them along to have them built in). If the game crashes, sst_crash.txt and the newest file in logs/ say where: please send both.

If the game doesn't start (no adb needed): open the app once, then connect the phone to a PC by USB (File transfer) and look in Android/data/org.sstrematch.sst_rematch/files/logs. If a file you expect isn't shown, unplug and plug the cable back in (the PC's view of the phone can lag behind).
- android_boot.txt: the phone, the libraries in the APK and each start-up step (the last line says how far the start got)
- android_logcat.txt: this run's lines of Android's log (SDL, the library loader, a native crash's "Fatal signal")
- android_logcat_last_run.txt and android_logcat_system_after_last_run.txt: the same for the run before, with the end of a crash that killed it
- android_last_exits.txt: why Android says the last runs ended (crash, out of memory, ...), with android_last_exit_trace_N.bin for a native crash
- stderr.log and sst_rematch_NNN.log: the game's own logs, once it gets that far

Open the app twice before copying them (the second start records how the first ended), and send the whole logs folder.

Updating: install the new APK over the old one. Don't uninstall first: uninstalling removes the app folder with the game files, unless you choose to keep the app's data when Android asks.