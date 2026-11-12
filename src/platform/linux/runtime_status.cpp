#include "runtime_status.h"
#include "json.h"
#include "xdg.h"
#include "mapped_file_identity.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <vector>
#include <cstdio>

#ifndef CR_VERSION_STRING
#define CR_VERSION_STRING "unknown"
#endif

namespace RuntimeStatus {
std::string ProcessStartTime(pid_t pid) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    std::string line, value;
    std::getline(file, line);
    const auto end = line.rfind(')');
    if (end == std::string::npos) return {};
    std::istringstream fields(line.substr(end + 1));
    for (int field = 3; field <= 22; ++field) if (!(fields >> value)) return {};
    return value;
}

std::string Path() { return XdgConfigHome() + "/CloudRedirect/runtime-status.json"; }

static Json::Value Boolean(bool value) {
    Json::Value result; result.type = Json::Type::Bool; result.boolVal = value; return result;
}

void Write(const char* state, const char* message, bool cloud, bool stats, bool playtime) {
    auto status = Json::Object();
    status.objVal["schema_version"] = Json::Number(1);
    status.objVal["pid"] = Json::Number(getpid());
    status.objVal["start_time"] = Json::String(ProcessStartTime(getpid()));
    status.objVal["library_version"] = Json::String(CR_VERSION_STRING);
    // Use the file actually backing this function, not its pathname: an
    // installer can replace the on-disk library while Steam retains the old one.
    const uintptr_t address = reinterpret_cast<uintptr_t>(&Write);
    std::ifstream mappings("/proc/self/maps");
    std::string mappingLine;
    while (std::getline(mappings, mappingLine)) {
        MappedFile::Mapping mapping;
        if (MappedFile::Parse(mappingLine, mapping) && address >= mapping.begin && address < mapping.end) {
            status.objVal["library_identity"] = Json::String(mapping.identity);
            break;
        }
    }
    status.objVal["state"] = Json::String(state);
    status.objVal["message"] = Json::String(message);
    auto hooks = Json::Object();
    hooks.objVal["cloud"] = Boolean(cloud);
    hooks.objVal["stats"] = Boolean(stats);
    hooks.objVal["playtime"] = Boolean(playtime);
    status.objVal["hooks"] = std::move(hooks);
    const auto path = Path();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (ec) return;
    std::string pattern = path + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const int fd = mkstemp(temporary.data());
    if (fd < 0) return;
    fchmod(fd, 0600);
    const auto text = Json::Stringify(status) + "\n";
    size_t written = 0;
    while (written < text.size()) {
        const auto count = write(fd, text.data() + written, text.size() - written);
        if (count <= 0) break;
        written += count;
    }
    const bool complete = written == text.size() && fsync(fd) == 0;
    close(fd);
    if (!complete || rename(temporary.data(), path.c_str())) unlink(temporary.data());
}
}
