// ReXGlue Recompiled Project

#include "sst_rematch_app.h"

#if defined(__APPLE__) && TARGET_OS_IPHONE
// UIKit owns the main thread: SDL's own main() starts UIApplicationMain and calls the main below (renamed SDL_main) once the app has launched
#include <SDL3/SDL_main.h>
#endif

REX_TITLE_APP(SstRematchApp)