#ifndef REX_PLATFORM_H
#define REX_PLATFORM_H

/*
 * Stable project platform macros.  Keep compiler detection and compiler
 * feature checks separate: platform branches use REX_PLATFORM_*; only
 * compiler-specific code uses __WATCOMC__, __GNUC__, and similar macros.
 */
#if defined(__OS2__) || defined(__EMX__)
#define REX_PLATFORM_OS2 1
#elif defined(__unix__) || defined(__unix) || defined(__linux__) \
    || (defined(__APPLE__) && defined(__MACH__)) \
    || defined(__FreeBSD__) || defined(__NetBSD__) \
    || defined(__OpenBSD__) || defined(__DragonFly__)
#define REX_PLATFORM_POSIX 1
#if defined(__linux__)
#define REX_PLATFORM_LINUX 1
#elif defined(__APPLE__) && defined(__MACH__)
#define REX_PLATFORM_MACOS 1
#elif defined(__FreeBSD__)
#define REX_PLATFORM_FREEBSD 1
#endif
#else
#error Unsupported C89 daemon platform
#endif

#endif
