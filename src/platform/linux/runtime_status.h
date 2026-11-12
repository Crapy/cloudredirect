#pragma once
#include <string>
#include <sys/types.h>
namespace RuntimeStatus {
std::string ProcessStartTime(pid_t pid);
std::string Path();
void Write(const char* state, const char* message, bool cloud = false,
           bool stats = false, bool playtime = false);
}
