#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
// Darwin exposes ucontext only with a feature level set before <ucontext.h>.
#define _XOPEN_SOURCE 700
#endif

#include <rex/platform.h>
#if REX_PLATFORM_LINUX || REX_PLATFORM_MAC

#include <rex/platform/thread.h>

#if defined(__APPLE__)
#pragma clang diagnostic ignored "-Wdeprecated-declarations" // Darwin deprecates the ucontext API
#endif

#include <cassert>
#include <memory>

#if REX_PLATFORM_ANDROID
#include <cstdint>

// Bionic has no getcontext / makecontext / swapcontext: a fiber's callee-saved registers (x19-x30, sp, d8-d15) are kept in its ucontext_t, which is far bigger than that
static_assert(sizeof(ucontext_t) >= 22 * 8);

extern "C" void rex_android_fiber_swap(void *save, const void *load);
__asm__(".text\n"
        ".globl rex_android_fiber_swap\n"
        ".hidden rex_android_fiber_swap\n"
        ".type rex_android_fiber_swap, %function\n"
        ".p2align 2\n"
        "rex_android_fiber_swap:\n"
        "  stp x19, x20, [x0, #0]\n"
        "  stp x21, x22, [x0, #16]\n"
        "  stp x23, x24, [x0, #32]\n"
        "  stp x25, x26, [x0, #48]\n"
        "  stp x27, x28, [x0, #64]\n"
        "  stp x29, x30, [x0, #80]\n"
        "  mov x9, sp\n"
        "  str x9, [x0, #96]\n"
        "  stp d8, d9, [x0, #104]\n"
        "  stp d10, d11, [x0, #120]\n"
        "  stp d12, d13, [x0, #136]\n"
        "  stp d14, d15, [x0, #152]\n"
        "  ldp x19, x20, [x1, #0]\n"
        "  ldp x21, x22, [x1, #16]\n"
        "  ldp x23, x24, [x1, #32]\n"
        "  ldp x25, x26, [x1, #48]\n"
        "  ldp x27, x28, [x1, #64]\n"
        "  ldp x29, x30, [x1, #80]\n"
        "  ldr x9, [x1, #96]\n"
        "  mov sp, x9\n"
        "  ldp d8, d9, [x1, #104]\n"
        "  ldp d10, d11, [x1, #120]\n"
        "  ldp d12, d13, [x1, #136]\n"
        "  ldp d14, d15, [x1, #152]\n"
        "  ret\n"
        ".size rex_android_fiber_swap, .-rex_android_fiber_swap\n"
        // A new fiber's first switch returns here (x30), on its own stack, with the function to run in x19; it never returns (a fiber switches away for good)
        ".globl rex_android_fiber_entry\n"
        ".hidden rex_android_fiber_entry\n"
        ".type rex_android_fiber_entry, %function\n"
        ".p2align 2\n"
        "rex_android_fiber_entry:\n"
        "  mov x29, #0\n"
        "  mov x30, #0\n"
        "  blr x19\n"
        "  brk #1\n"
        ".size rex_android_fiber_entry, .-rex_android_fiber_entry\n");
extern "C" void rex_android_fiber_entry();
#endif

namespace rex::platform
{
  namespace
  {
    thread_local Fiber *g_current_fiber = nullptr;

#if REX_PLATFORM_ANDROID
    // The saved registers inside a fiber's ucontext_t
    struct AndroidFiberRegs
    {
      uint64_t x19_x30[12];
      uint64_t sp;
      uint64_t d8_d15[8];
    };

    AndroidFiberRegs *Regs(ucontext_t &context) { return reinterpret_cast<AndroidFiberRegs *>(&context); }
#endif
  } // namespace

  Fiber *Fiber::GetCurrent()
  {
    return g_current_fiber;
  }

  Fiber *Fiber::ConvertCurrentThread()
  {
    auto f = std::make_unique<Fiber>();
#if REX_PLATFORM_ANDROID
    // (the registers are saved by the first switch away from it)
#else
    if (getcontext(&f->context_) == -1)
    {
      return nullptr;
    }
#endif

    f->is_thread_fiber_ = true;
    g_current_fiber = f.get();
    return f.release();
  }

  Fiber *Fiber::Create(size_t stack_size, void (*entry)(void *), void *arg)
  {
    auto f = std::make_unique<Fiber>();
    f->entry_ = entry;
    f->arg_ = arg;
    f->stack_.resize(stack_size);

#if REX_PLATFORM_ANDROID
    AndroidFiberRegs *regs = Regs(f->context_);
    *regs = {};
    regs->x19_x30[0] = reinterpret_cast<uint64_t>(&Fiber::Trampoline);                            // x19: what rex_android_fiber_entry runs
    regs->x19_x30[11] = reinterpret_cast<uint64_t>(&rex_android_fiber_entry);                     // x30: where the first switch returns to
    regs->sp = (reinterpret_cast<uint64_t>(f->stack_.data()) + f->stack_.size()) & ~uint64_t(15); // (the stack's top, 16-byte aligned)
    return f.release();
#else
    if (getcontext(&f->context_) == -1)
    {
      return nullptr;
    }

    f->context_.uc_stack.ss_sp = f->stack_.data();
    f->context_.uc_stack.ss_size = f->stack_.size();
    f->context_.uc_link = nullptr;
    makecontext(&f->context_, &Fiber::Trampoline, 0);
    return f.release();
#endif
  }

  /*static*/ void Fiber::Trampoline()
  {
    Fiber *f = g_current_fiber;
    f->entry_(f->arg_);
  }

  void Fiber::SwitchTo(Fiber *target)
  {
    Fiber *from = g_current_fiber;
    g_current_fiber = target;
#if REX_PLATFORM_ANDROID
    rex_android_fiber_swap(&from->context_, &target->context_);
#else
    swapcontext(&from->context_, &target->context_);
#endif
  }

  void Fiber::Destroy()
  {
    if (is_thread_fiber_)
    {
      if (g_current_fiber == this)
      {
        g_current_fiber = nullptr;
      }
    }
    else
    {
      assert(this != g_current_fiber && "Destroy called on the currently running fiber");
    }

    delete this;
  }
} // namespace rex::platform

#endif // REX_PLATFORM_LINUX || REX_PLATFORM_MAC