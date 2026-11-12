"""Run the optional stats probe against a fake SDK; no Steam/account required."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MOCK = r'''
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
static int object, reads, pending;
static void* utilsMethods[10];
static void** utilsObject = utilsMethods;
#ifdef SDK012
static bool ready;
#else
static bool ready = true;
#endif
static void trace(const char* operation) {
    FILE* f = fopen(getenv("TRACE"), "a"); fprintf(f, "%s\n", operation); fclose(f);
}
static uint32_t virtualApp(void*) {
    const char* value = getenv("VIRTUAL_APP");
    return strtoul(value ? value : getenv("MOCK_APP"), nullptr, 10);
}
extern "C" {
int SteamAPI_InitFlat(char*) { trace("init"); utilsMethods[9] = reinterpret_cast<void*>(&virtualApp); return 0; }
void SteamAPI_Shutdown() { trace("shutdown"); }
int SteamAPI_GetHSteamUser() { return getenv("NO_USER") ? 0 : 42; }
// Deliberately stale accessor: production must use explicit context lookup.
void* SteamAPI_SteamUtils_v010() { abort(); }
uint32_t SteamAPI_ISteamUtils_GetAppID(void* self) {
    if (self != &utilsObject) abort();
    const char* value = getenv("FLAT_APP");
    return strtoul(value ? value : getenv("MOCK_APP"), nullptr, 10);
}
void* SteamInternal_FindOrCreateUserInterface(int user, const char* version) {
    if (user == 0 && strcmp(version, "SteamUtils010") == 0) return &utilsObject;
#ifdef SDK012
    const char* expected = "STEAMUSERSTATS_INTERFACE_VERSION012";
#else
    const char* expected = "STEAMUSERSTATS_INTERFACE_VERSION013";
#endif
    if (user != 42 || strcmp(version, expected)) abort();
    trace("get-stats-interface"); return &object;
}
#ifndef OMIT_STATS
#ifdef SDK012
void* SteamAPI_SteamUserStats_v012() { abort(); }
#else
void* SteamAPI_SteamUserStats_v013() { abort(); }
#endif
#endif
#if defined(SDK012) && !defined(OMIT_REQUEST)
bool SteamAPI_ISteamUserStats_RequestCurrentStats(void*) {
    trace("request-current");
    if (getenv("REQUEST_FAIL")) return false;
    pending = 1101; return true;
}
#endif
bool SteamAPI_ISteamUserStats_GetStatInt32(void*, const char*, int32_t* value) {
    if (!ready) abort();
    trace("get-int"); *value = getenv("UNSTABLE") && reads++ ? 43 : 42; return !getenv("READ_FAIL");
}
bool SteamAPI_ISteamUserStats_SetStatInt32(void*, const char*, int32_t value) {
    if (value != 42) abort(); trace("set-int-exact"); return true;
}
bool SteamAPI_ISteamUserStats_GetStatFloat(void*, const char*, float* value) {
    if (!ready) abort();
    trace("get-float"); *value = 42.5f; return !getenv("READ_FAIL");
}
bool SteamAPI_ISteamUserStats_SetStatFloat(void*, const char*, float value) {
    if (value != 42.5f) abort(); trace("set-float-exact"); return true;
}
bool SteamAPI_ISteamUserStats_StoreStats(void*) { trace("store"); pending = 1102; return true; }
int SteamAPI_GetHSteamPipe() { return 1; }
void SteamAPI_ManualDispatch_Init() {}
void SteamAPI_ManualDispatch_RunFrame(int) {}
struct Callback { int user, callback; uint8_t* bytes; int length; };
bool SteamAPI_ManualDispatch_GetNextCallback(int, Callback* callback) {
    if (!pending) return false;
    static uint8_t payload[24]; uint64_t app = 2321470;
    int result = getenv(pending == 1101 ? "RECEIVED_ERROR" : "RESULT_ERROR") ? 16 : 1;
    memcpy(payload, &app, 8); memcpy(payload + 8, &result, 4);
    *callback = {1,pending,payload,sizeof(payload)}; return true;
}
void SteamAPI_ManualDispatch_FreeLastCallback(int) {
    if (pending == 1101) { trace("received-current"); ready = !getenv("RECEIVED_ERROR"); }
    pending = 0;
}
}
'''


class StatsProbeContextTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="cloudredirect-stats-probe-")
        cls.directory = Path(cls.temporary.name)
        cls.executable = cls.directory / "probe"
        cls.library = cls.directory / "libsteam_api.so"
        cls.missing = cls.directory / "missing.so"
        cls.legacy = cls.directory / "sdk012.so"
        cls.no_request = cls.directory / "sdk012-no-request.so"
        source = cls.directory / "mock.cpp"
        source.write_text(MOCK)
        compiler = os.environ.get("CXX", "g++")
        subprocess.run([compiler, "-std=c++17", str(ROOT / "tools/stats-store-probe.cpp"),
                        "-ldl", "-pthread", "-o", str(cls.executable)], check=True)
        for library, options in [(cls.library, []), (cls.missing, ["-DOMIT_STATS"]),
                                 (cls.legacy, ["-DSDK012"]),
                                 (cls.no_request, ["-DSDK012", "-DOMIT_REQUEST"])]:
            subprocess.run([compiler, "-std=c++17", "-shared", "-fPIC", *options,
                            str(source), "-o", str(library)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def probe(self, kind="int", library=None, **variables):
        trace = self.directory / "trace.txt"
        trace.unlink(missing_ok=True)
        environment = dict(os.environ, TRACE=str(trace), MOCK_APP="2321470")
        environment.update(variables)
        result = subprocess.run([str(self.executable), str(library or self.library),
                                 "2321470", kind, "ExistingStat"], env=environment,
                                capture_output=True, text=True, timeout=20)
        return result, trace.read_text().splitlines() if trace.exists() else []

    def test_context_mismatch_precedes_all_stat_access(self):
        result, trace = self.probe(MOCK_APP="0")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(trace, ["init", "shutdown"])

    def test_missing_export_precedes_initialization(self):
        result, trace = self.probe(library=self.missing)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(trace, [])

    def test_failed_or_changing_read_never_writes(self):
        for variables in [{"READ_FAIL": "1"}, {"UNSTABLE": "1"}]:
            result, trace = self.probe(**variables)
            self.assertEqual(result.returncode, 1)
            self.assertNotIn("set-int-exact", trace)
            self.assertNotIn("store", trace)

    def test_exact_int_and_float_resubmission(self):
        for kind in ["int", "float"]:
            result, trace = self.probe(kind)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(trace.count(f"set-{kind}-exact"), 1)
            self.assertEqual(trace.count("store"), 1)
            self.assertIn("same=1", result.stdout)
            self.assertIn("UserStatsStored_result=1", result.stdout)

    def test_server_error_is_not_success(self):
        result, trace = self.probe(RESULT_ERROR="1")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(trace.count("store"), 1)
        self.assertIn("UserStatsStored_result=16", result.stdout)

    def test_sdk012_waits_for_current_stats_before_access(self):
        for kind in ["int", "float"]:
            result, trace = self.probe(kind, library=self.legacy)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertLess(trace.index("request-current"), trace.index("received-current"))
            self.assertLess(trace.index("received-current"), trace.index("get-" + kind))
            self.assertIn("stats_interface=012", result.stdout)
            self.assertIn("UserStatsReceived_result=1", result.stdout)

    def test_sdk012_request_failures_precede_stat_access(self):
        for variables in [{"REQUEST_FAIL": "1"}, {"RECEIVED_ERROR": "1"}]:
            result, trace = self.probe(library=self.legacy, **variables)
            self.assertEqual(result.returncode, 1)
            self.assertNotIn("get-int", trace)
            self.assertNotIn("store", trace)

    def test_sdk012_missing_request_precedes_initialization(self):
        result, trace = self.probe(library=self.no_request)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(trace, [])

    def test_sdk012_context_mismatch_precedes_request(self):
        result, trace = self.probe(library=self.legacy, MOCK_APP="480")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(trace, ["init", "shutdown"])

    def test_disagreeing_context_checks_precede_stats_interface(self):
        for variables in [{"FLAT_APP": "480"}, {"VIRTUAL_APP": "480"}]:
            result, trace = self.probe(**variables)
            self.assertEqual(result.returncode, 1)
            self.assertEqual(trace, ["init", "shutdown"])

    def test_no_user_precedes_stats_interface(self):
        result, trace = self.probe(NO_USER="1")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(trace, ["init", "shutdown"])


if __name__ == "__main__":
    unittest.main()
