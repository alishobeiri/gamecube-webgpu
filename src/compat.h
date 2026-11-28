// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: force-included into every Dolphin/external C++ translation unit (see cmake/inject.cmake).
// Keeps the vendored sources unpatched.
#pragma once
#ifdef __EMSCRIPTEN__
// SFML refuses to compile on a UNIX it does not know. Emscripten's sockets are POSIX/Linux-like,
// so let its Config.hpp pick the Linux branch (only while that one header is read).
#if !defined(__linux__) && __cplusplus >= 201703L
#define __linux__ 1
#include <SFML/Config.hpp>
#undef __linux__
#endif
// Common/Timer.cpp: non-Linux UNIX path wants BSD's CLOCK_UPTIME.
#include <time.h>
// Core/IOS/Network/Socket.h: its generic-UNIX branch forgets these.
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
typedef struct pollfd pollfd_t;
#ifndef CLOCK_UPTIME
#define CLOCK_UPTIME CLOCK_MONOTONIC
#endif
#endif
