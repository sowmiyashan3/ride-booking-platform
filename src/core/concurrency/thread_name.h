// Name the current thread (shows up in top -H, perf, gdb and flame graphs).
#pragma once

#include <pthread.h>

#include <string>

namespace ul {

inline void set_thread_name(const std::string& name) {
    pthread_setname_np(pthread_self(), name.substr(0, 15).c_str());  // Linux limit: 15 chars
}

}  // namespace ul
