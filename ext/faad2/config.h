// ===================================================================
// ext/faad2/config.h — FAAD2 build configuration for Pico Pal
// ===================================================================
// libfaad/common.h includes this ("../config.h") when HAVE_CONFIG_H is
// defined, which CMakeLists.txt does for the FAAD2 sources only.
//
// AAC-LC ONLY, patent-clean: AAC-LC's patents expired in 2017. SBR / PS
// (HE-AAC v1/v2) are still patented and are NOT built: DISABLE_SBR, and
// their sources (sbr_*.c, ps_*.c) are not in this tree at all. LC_ONLY_DECODER
// also drops MAIN, LTP, LD, SSR and the error-resilient tools.
//
// Floating point (FIXED_POINT not defined): the RP2350's Cortex-M33 has a
// single-precision FPU, and the float build was both faster and more accurate
// than FAAD2's fixed-point one (README.md, Benchmark).
#ifndef PICO_PAL_FAAD2_CONFIG_H
#define PICO_PAL_FAAD2_CONFIG_H

#define PACKAGE_VERSION "2.11.4"

#define HAVE_STRING_H   1
#define HAVE_STDINT_H   1
#define HAVE_INTTYPES_H 1

#define LC_ONLY_DECODER
#define DISABLE_SBR

#endif
