#pragma once

// The exception being handled (call from a catch block or terminate handler)

#include <string>
#include <typeinfo>

#if defined(__APPLE__)
#include <cxxabi.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace sst::debug
{
  inline std::string CurrentExceptionText()
  {
#if defined(__APPLE__)
    const std::type_info *type = abi::__cxa_current_exception_type();

    if (!type)
      return "no exception";

    std::string out = type->name();

    // Libobjc throws the NSException's pointer itself, with a type whose name is its class
    if (objc_getClass(type->name()))
    {
      if (void *thrown = abi::__cxa_current_primary_exception())
      {
        id object = *static_cast<id *>(thrown);
        using MsgId = id (*)(id, SEL);
        using MsgText = const char *(*)(id, SEL);
        const auto text = [&](const char *selector) -> std::string
        {
          id s = object ? reinterpret_cast<MsgId>(objc_msgSend)(object, sel_registerName(selector)) : nullptr;
          const char *c = s ? reinterpret_cast<MsgText>(objc_msgSend)(s, sel_registerName("UTF8String")) : nullptr;
          return c ? c : "";
        };

        if (object && class_respondsToSelector(object_getClass(object), sel_registerName("reason")))
          out += " " + text("name") + ": " + text("reason");

        abi::__cxa_decrement_exception_refcount(thrown);
      }
    }

    return out;
#else
    return "non-standard exception";
#endif
  }
}