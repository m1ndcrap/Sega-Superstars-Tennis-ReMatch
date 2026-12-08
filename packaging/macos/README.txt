SST Rematch - macOS build

Needs: macOS 13.3 Ventura or newer and your own copy of the game files. Use the package for your Mac's chip:
  sst_rematch_macos_arm64: Apple silicon (M1 and newer). Draws with Metal on macOS 15 and newer, with Vulkan (MoltenVK) on 13-14.
  sst_rematch_macos_x86_64: Intel Macs (Vulkan / MoltenVK). It also runs on Apple silicon through Rosetta, more slowly.
(Apple menu -> About This Mac shows the chip.)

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
To use Vulkan (MoltenVK) instead of Metal on an Apple silicon Mac, add this to sst_rematch.toml in that folder:
  [sst]
  gpu_api = "vulkan"
If the game crashes, sst_crash.txt (and the newest file in logs/) in that folder says where: please send both.