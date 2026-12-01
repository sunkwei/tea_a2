// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// net_nss.h -- name resolution in a *statically* linked binary.
//
// A statically linked glibc cannot use the NSS modules that /etc/nsswitch.conf
// names (libnss_resolve.so.2, libnss_mdns*.so.2, libnss_myhostname.so.2):
// getaddrinfo() dlopen()s them, and mixing a shared module into a static binary
// does not work. glibc 2.27 (Ubuntu 18.04) segfaults; glibc 2.35 (Arm GNU 11.3)
// aborts in dl-call-libc-early-init.c with "Assertion `sym != NULL' failed".
// Both were reproduced with a 20-line static probe, the second one on the
// aarch64 device itself (rc=134 without the pin, rc=0 with it).
//
// Pinning the "hosts" database to the two implementations glibc *compiles in*
// ("files" and "dns") keeps name resolution working and never touches a module.
// The trade-off, which only applies to static builds: systemd-resolved's NSS
// front end and mDNS are bypassed. Plain DNS still works - /etc/resolv.conf
// names a real server there (the 127.0.0.53 stub on systemd-resolved hosts).
#pragma once

#include <mutex>

#if defined(TEA_STATIC_LIBC) && defined(__GLIBC__)
// glibc internal, but exported (libc.a: nss_database.o). It is how a static
// binary selects the built-in nss_files/nss_dns instead of the dlopen'd ones.
extern "C" int __nss_configure_lookup(const char* db, const char* configuration);
#endif

namespace tea {

/// Restrict the "hosts" NSS database to glibc's built-in "files dns".
///
/// Call it before the first getaddrinfo() of a statically linked build; it is
/// idempotent and thread safe, and a no-op (returning true) everywhere else.
inline bool configure_nss_for_static_build() {
#if defined(TEA_STATIC_LIBC) && defined(__GLIBC__)
  static std::once_flag once;
  static int rc = 0;
  std::call_once(once, []() { rc = __nss_configure_lookup("hosts", "files dns"); });
  return rc == 0;
#else
  return true;
#endif
}

}  // namespace tea
