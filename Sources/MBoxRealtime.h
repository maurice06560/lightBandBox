#pragma once

//==============================================================================
// MBOX_NONBLOCKING marks a function as real-time: it must not allocate, lock, block or do
// I/O. Place it after the parameter list (and after noexcept), before override:
//   void process (float* data, int size) noexcept MBOX_NONBLOCKING;
//
// It is Clang's [[clang::nonblocking]] only in a RealtimeSanitizer build (CMake option
// MBOX_SANITIZE=realtime, which defines MBOX_REALTIME_SANITIZER=1): the sanitizer then
// reports, at run time, any allocation, lock or system call made while such a function runs.
// In every other build it expands to nothing, so Clang's compile-time function effect
// warnings (-Wfunction-effects) don't fire on code calling unannotated functions.
//==============================================================================
#if defined (MBOX_REALTIME_SANITIZER) && MBOX_REALTIME_SANITIZER && defined (__has_cpp_attribute)
 #if __has_cpp_attribute (clang::nonblocking)
  #define MBOX_NONBLOCKING [[clang::nonblocking]]
 #endif
#endif

#ifndef MBOX_NONBLOCKING
 #define MBOX_NONBLOCKING
#endif
