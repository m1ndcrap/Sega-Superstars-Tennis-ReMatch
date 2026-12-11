// The sst graphics driver's module, registered by the app

#pragma once

#include <rex/module.h>

namespace sst::gpu
{
  rex::IModule &DriverModule();
}