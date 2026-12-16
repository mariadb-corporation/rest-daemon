/*
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

// The sanitizers' defaults, linked into every executable of a WITH_ASAN,
// WITH_UBSAN or WITH_TSAN build (cmake/sanitizers.cmake), so that ctest, the
// functional suite and a binary run by hand behave alike. ASAN_OPTIONS,
// LSAN_OPTIONS, UBSAN_OPTIONS and TSAN_OPTIONS still override them.

#define MRSD_SANITIZER_DEFAULT \
  extern "C" __attribute__((visibility("default"), used))

// Leaks are reported on macOS too, where LeakSanitizer is off by default;
// not with Xcode's clang, whose runtime aborts at startup on detect_leaks=1
// ("not supported on this platform").
#if defined(__apple_build_version__)
MRSD_SANITIZER_DEFAULT const char *__asan_default_options() { return ""; }
#else
MRSD_SANITIZER_DEFAULT const char *__asan_default_options() {
  return "detect_leaks=1";
}
#endif

MRSD_SANITIZER_DEFAULT const char *__ubsan_default_options() {
  return "print_stacktrace=1";
}

MRSD_SANITIZER_DEFAULT const char *__tsan_default_options() {
  return "second_deadlock_stack=1";
}

// libFuzzer's RSS monitor, a thread it detaches: what std::thread allocated
// for it is still in use when the process exits. And libFuzzer's report of a
// newly covered function (-print_pcs, -print_funcs): on macOS the sanitizer
// symbolizes it with dladdr() and __cxa_demangle(), and keeps the buffer;
// reported at exit, it fails a fuzz run without a failing input.
MRSD_SANITIZER_DEFAULT const char *__lsan_default_suppressions() {
  return "leak:fuzzer::StartRssThread\n"
         "leak:fuzzer::DescribePC\n";
}
