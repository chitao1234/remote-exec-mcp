#pragma once

// Keep compiler target detection here. POSIX identifies the shared set of
// implementations used by the supported Unix-like targets.
#if defined(__OS2__) || defined(__EMX__)
#error The C++ daemon does not yet support OS/2
#elif defined(__CYGWIN__)
#define REMOTE_EXEC_CPP_PLATFORM_CYGWIN 1
#ifdef _WIN32
#define REMOTE_EXEC_CPP_PLATFORM_WIN32 1
#else
#define REMOTE_EXEC_CPP_PLATFORM_POSIX 1
#endif
#elif defined(_WIN32)
#define REMOTE_EXEC_CPP_PLATFORM_WIN32 1
#else
#if defined(__ANDROID__)
#define REMOTE_EXEC_CPP_PLATFORM_ANDROID 1
#elif defined(__linux__)
#define REMOTE_EXEC_CPP_PLATFORM_LINUX 1
#elif defined(__APPLE__) && defined(__MACH__)
#define REMOTE_EXEC_CPP_PLATFORM_MACOS 1
#elif defined(__HAIKU__)
#define REMOTE_EXEC_CPP_PLATFORM_HAIKU 1
#elif defined(__sun)
#define REMOTE_EXEC_CPP_PLATFORM_SUNOS 1
#elif defined(__FreeBSD__)
#define REMOTE_EXEC_CPP_PLATFORM_FREEBSD 1
#elif defined(__NetBSD__)
#define REMOTE_EXEC_CPP_PLATFORM_NETBSD 1
#elif defined(__OpenBSD__)
#define REMOTE_EXEC_CPP_PLATFORM_OPENBSD 1
#elif defined(__DragonFly__)
#define REMOTE_EXEC_CPP_PLATFORM_DRAGONFLY 1
#elif !defined(__unix__) && !defined(__unix)
#error Unsupported C++ daemon target platform
#endif
#define REMOTE_EXEC_CPP_PLATFORM_POSIX 1
#endif
