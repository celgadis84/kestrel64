#pragma once
// Replace the running process with a fresh copy of the emulator (Linux and macOS).
//
// Used by the menu ("restart to apply") and by rom.load. Windows uses CreateProcess instead.
// execv keeps the pid and the terminal, but also every descriptor that is not close-on-exec:
// without marking them, the new process would find the telemetry port still taken by itself.
// Call it with audio and telemetry already closed.

#ifndef _WIN32

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace kestrel {

inline auto exePath() -> std::string {
#ifdef __APPLE__
  char buf[PATH_MAX] = {};
  uint32_t n = sizeof buf;
  if(_NSGetExecutablePath(buf, &n) != 0) return {};
  char real[PATH_MAX] = {};
  return realpath(buf, real) ? real : buf;
#else
  char buf[PATH_MAX] = {};
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  return n > 0 ? std::string(buf, (size_t)n) : std::string();
#endif
}

// Solo vuelve si falla.
inline auto relaunchSelf(const std::vector<std::string>& args) -> void {
  const std::string exe = exePath();
  if(exe.empty()) { std::fprintf(stderr, "[relaunch] no se encuentra el ejecutable\n"); return; }
  std::vector<char*> av;
  av.push_back(const_cast<char*>(exe.c_str()));
  for(const auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
  av.push_back(nullptr);
  std::fflush(nullptr);
  long top = sysconf(_SC_OPEN_MAX);
  if(top < 0 || top > 4096) top = 4096;
  for(int fd = 3; fd < (int)top; fd++) {
    const int fl = fcntl(fd, F_GETFD);
    if(fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
  }
  execv(exe.c_str(), av.data());
  std::perror("[relaunch] execv");
}

}  // namespace kestrel

#endif  // !_WIN32
