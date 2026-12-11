// Guest address space from the SDK title runtime

#pragma once

#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>
#include <rex/memory.h>

namespace sst
{
  // nullptr until the title is loaded
  inline rex::kernel::GuestAddressSpace *GuestSpace()
  {
    rex::kernel::TitleRuntime *runtime = REX_RUNTIME();
    return runtime && runtime->IsLoaded() ? &runtime->GetAddressSpace() : nullptr;
  }
}