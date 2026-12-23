#include "diagnose.h"
#include "runtime_status.h"
#include "xdg.h"
#include "json.h"
#include "mapped_file_identity.h"
#include <elf.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <unistd.h>
#include <cstring>

namespace fs = std::filesystem;
static Json::Value Boolean(bool value) { Json::Value v; v.type = Json::Type::Bool; v.boolVal = value; return v; }
// Empty as well when the process it is about ends meanwhile: reading its file fails then, which
// an istreambuf_iterator would throw.
static std::string ReadText(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return file.is_open() && text.good() ? text.str() : std::string();
}
static std::string Architecture(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    unsigned char header[20]{};
    if (!file.read(reinterpret_cast<char*>(header), sizeof(header))) return "missing";
    if (memcmp(header, ELFMAG, SELFMAG) || header[EI_DATA] != ELFDATA2LSB) return "invalid";
    const unsigned machine = header[18] | unsigned(header[19]) << 8;
    if (header[EI_CLASS] == ELFCLASS64 && machine == EM_X86_64) return "x86_64";
    if (header[EI_CLASS] == ELFCLASS32 && machine == EM_386) return "i386";
    return "unsupported";
}
static std::string ManifestVersion(const fs::path& root) {
    std::error_code ec;
    fs::directory_iterator it(root / "package", ec);
    if (ec) return {};
    for (const auto& entry : it) {
        const auto name = entry.path().filename().string();
        if (name.find("steamrt64.manifest") == std::string::npos) continue;
        std::istringstream input(ReadText(entry.path()));
        std::string line;
        while (std::getline(input, line)) {
            const auto at = line.find("\"version\"");
            if (at == std::string::npos) continue;
            const auto quote = line.find('"', at + 9);
            if (quote != std::string::npos) return line.substr(quote + 1, line.find('"', quote + 1) - quote - 1);
        }
    }
    return {};
}

int Diagnose(bool jsonOutput) {
    auto result = Json::Object();
    result.objVal["schema_version"] = Json::Number(1);
    const fs::path data = fs::path(XdgDataHome()) / "CloudRedirect";
    const auto library = data / "cloud_redirect.so";
    const auto libraryArch = Architecture(library);
    const auto installedIdentity = MappedFile::IdentityAtPath(library.string());
    const auto cliArch = Architecture(data / "cloud_redirect_cli");
    const bool installed = libraryArch != "missing";
    bool running = false, loaded = false, ready = false, differentLibraryLoaded = false;
    bool compatible = installed && libraryArch == "x86_64" && cliArch == "x86_64";
    std::string state = installed ? "installed" : "not_installed";
    std::string message = installed ? "Installed; Steam is not running." : "CloudRedirect is not installed.";
    auto status = Json::Parse(ReadText(RuntimeStatus::Path()));
    std::error_code ec;
    fs::directory_iterator processes("/proc", ec);
    for (const fs::directory_iterator end; !ec && processes != end; processes.increment(ec)) {
        const fs::directory_entry& entry = *processes;
        const auto id = entry.path().filename().string();
        if (id.empty() || !std::all_of(id.begin(), id.end(), [](char c){return c >= '0' && c <= '9';})) continue;
        const auto comm = ReadText(entry.path() / "comm");
        if (comm != "steam\n") continue;
        running = true;
        auto executable = fs::read_symlink(entry.path() / "exe", ec);
        if (ec) { ec.clear(); continue; }
        const auto steamArch = Architecture(entry.path() / "exe");
        result.objVal["steam_arch"] = Json::String(steamArch);
        result.objVal["steam_build"] = Json::String(ManifestVersion(executable.parent_path().parent_path()));
        const auto maps = ReadText(entry.path() / "maps");
        // The bootstrapper is also called steam; only the actual client maps
        // steamclient.so. Do not accept another process's readiness record.
        if (maps.find("/steamclient.so") == std::string::npos) continue;
        bool mapped = false;
        std::string mappedIdentity;
        std::istringstream mappingLines(maps);
        std::string mappingLine;
        while (std::getline(mappingLines, mappingLine)) {
            MappedFile::Mapping mapping;
            if (!MappedFile::Parse(mappingLine, mapping)) continue;
            if (MappedFile::MatchesInstalled(mapping, installedIdentity, (entry.path() / "root").string())) {
                mapped = true;
                mappedIdentity = mapping.identity;
            }
            else if (mappingLine.find("/cloud_redirect.so") != std::string::npos) differentLibraryLoaded = true;
        }
        loaded = loaded || mapped;
        if (steamArch != "x86_64") compatible = false;
        if (mapped) {
            state = "loaded"; message = "Library loaded; waiting for hook initialization.";
            const auto pid = static_cast<pid_t>(std::stol(id));
            if (status["pid"].integer() == pid && !status["start_time"].str().empty() &&
                status["start_time"].str() == RuntimeStatus::ProcessStartTime(pid) &&
                status["library_identity"].str() == mappedIdentity) {
                const auto reported = status["state"].str();
                if (reported == "ready" || reported == "incompatible" || reported == "loaded") state = reported;
                message = status["message"].str();
                ready = state == "ready" && status["hooks"]["cloud"].boolean();
                if (state == "incompatible") compatible = false;
                result.objVal["hooks"] = status["hooks"];
                result.objVal["library_version"] = status["library_version"];
            }
        }
    }
    if (installed && !compatible) { state = "incompatible"; ready = false;
        if (libraryArch != "x86_64" || cliArch != "x86_64") message = "Steam requires a matching x86_64 library and CLI; installed payload is incompatible.";
    } else if (running && !loaded && installed) {
        message = differentLibraryLoaded
            ? "A different CloudRedirect library is loaded. Restart Steam after deploying the matching library and CLI."
            : "Installed, but not loaded in Steam. Check the launcher preload and its startup log.";
    }
    if (access((XdgConfigHome() + "/CloudRedirect/disable").c_str(), F_OK) == 0) {
        ready = false; if (loaded) state = "loaded"; message = "CloudRedirect is disabled by its kill-switch file.";
    }
    result.objVal["state"] = Json::String(state);
    result.objVal["message"] = Json::String(message);
    result.objVal["installed"] = Boolean(installed);
    result.objVal["steam_running"] = Boolean(running);
    result.objVal["loaded"] = Boolean(loaded);
    result.objVal["ready"] = Boolean(ready);
    result.objVal["compatible"] = Boolean(compatible);
    result.objVal["library_arch"] = Json::String(libraryArch);
    result.objVal["cli_arch"] = Json::String(cliArch);
    std::cout << (jsonOutput ? Json::Stringify(result) : state + ": " + message) << '\n';
    return 0;
}
