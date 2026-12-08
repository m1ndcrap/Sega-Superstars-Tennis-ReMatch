SST Rematch - macOS build

Needs: a Mac with Apple Silicon (M1 or newer), macOS 13.3 Ventura or newer, and your own copy of the game files.

1. Move "SST Rematch.app" to your Applications folder.
2. Copy the game's files into a folder named "assets" in:
     ~/Library/Application Support/SST Rematch/
   (In Finder: Go > Go to Folder..., paste the path; create the "SST Rematch" folder if it isn't there yet.)
   An "assets" folder next to "SST Rematch.app" works too.
3. Open the app. The build isn't notarised by Apple, so the first time macOS refuses to open it:
     macOS 15 and newer: open System Settings > Privacy & Security, scroll down to "SST Rematch was blocked" and click Open Anyway.
     macOS 13-14: Control-click the app, choose Open, then Open again.
   Or, in Terminal:  xattr -dr com.apple.quarantine "/Applications/SST Rematch.app"

Everything the game writes goes to ~/Library/Application Support/SST Rematch: settings (sst_settings.ini, sst_keys.ini), saves, logs/ and cache/. The shaders come precompiled; the few the game creates while running compile once on first use (expect a few short hitches on the first match).
If the game crashes, sst_crash.txt (and the newest file in logs/) in that folder says where: please send both.