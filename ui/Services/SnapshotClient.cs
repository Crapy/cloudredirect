using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using CloudRedirect.Resources;

namespace CloudRedirect.Services;

/// <summary>
/// Save snapshots, through the native CLI's snapshot-* commands. The DLL keeps
/// a content-addressed snapshot store per game under
/// &lt;Steam&gt;\cloud_redirect\snapshots\&lt;account&gt;\&lt;app&gt;\; every command
/// prints one JSON object on stdout.
/// </summary>
public static class SnapshotClient
{
    /// <summary>Default for config.json "snapshot_keep" (matches the DLL).</summary>
    public const int DefaultKeep = 30;
    public const int MaxKeep = 1000;

    public sealed record CliResult(bool Ok, JsonElement? Json, string Error, string ErrorCode);

    public sealed record SnapshotApp(string AccountId, uint AppId, int Count, long LatestCreated, long DiskBytes);

    public sealed record SnapshotFile(string Name, long Size, long Timestamp);

    public sealed record Snapshot(
        string Id, long Created, long ChangeNumber, string Kind, string Label, string Machine,
        int FileCount, long TotalSize, IReadOnlyList<SnapshotFile> Files);

    public sealed record RestoreResult(
        bool Ok, string Error, string ErrorCode, bool DryRun, bool SteamRunning, bool LocalOnly,
        long NewCn, int Files, int Added, int Changed, int Removed,
        IReadOnlyList<string> PreRestoreIds, IReadOnlyList<string> Warnings,
        bool SessionActiveElsewhere);

    /// <summary>The DLL's cloud root: &lt;Steam&gt;\cloud_redirect (no trailing slash).</summary>
    public static string? GetCloudRoot()
    {
        var steamPath = SteamDetector.FindSteamPath();
        return steamPath == null ? null : Path.Combine(steamPath, "cloud_redirect");
    }

    /// <summary>The configured provider id, or "local" when none is set up.</summary>
    public static string GetProvider()
    {
        var provider = SteamDetector.ReadConfig()?.Provider;
        return string.IsNullOrWhiteSpace(provider) ? "local" : provider!;
    }

    /// <summary>config.json "snapshot_keep", clamped like the DLL does.</summary>
    public static int ReadKeep()
    {
        try
        {
            var path = SteamDetector.GetConfigFilePath();
            if (!File.Exists(path)) return DefaultKeep;
            using var doc = JsonDocument.Parse(File.ReadAllText(path));
            if (doc.RootElement.TryGetProperty("snapshot_keep", out var v) &&
                v.ValueKind == JsonValueKind.Number && v.TryGetInt32(out var keep))
                return Math.Clamp(keep, 0, MaxKeep);
        }
        catch { }
        return DefaultKeep;
    }

    public static void SaveKeep(int keep)
    {
        keep = Math.Clamp(keep, 0, MaxKeep);
        ConfigHelper.SaveConfig(SteamDetector.GetConfigFilePath(),
            new[] { "snapshot_keep" },
            writer => writer.WriteNumber("snapshot_keep", keep));
    }

    /// <summary>
    /// Steam accounts that have CloudRedirect saves or snapshots on this PC
    /// (numeric folder names under storage\ and snapshots\).
    /// </summary>
    public static List<string> FindAccounts(string cloudRoot)
    {
        var accounts = new SortedSet<string>(StringComparer.Ordinal);
        foreach (var sub in new[] { "storage", "snapshots" })
        {
            try
            {
                var dir = Path.Combine(cloudRoot, sub);
                if (!Directory.Exists(dir)) continue;
                foreach (var d in Directory.GetDirectories(dir))
                {
                    var name = Path.GetFileName(d);
                    if (uint.TryParse(name, NumberStyles.None, CultureInfo.InvariantCulture, out var id) && id != 0)
                        accounts.Add(name);
                }
            }
            catch { }
        }
        return accounts.ToList();
    }

    /// <summary>Games with local CloudRedirect saves for one account (storage\&lt;account&gt;\&lt;app&gt;).</summary>
    public static List<uint> FindManagedApps(string cloudRoot, string accountId)
    {
        var apps = new List<uint>();
        try
        {
            var dir = Path.Combine(cloudRoot, "storage", accountId);
            if (!Directory.Exists(dir)) return apps;
            foreach (var d in Directory.GetDirectories(dir))
            {
                if (uint.TryParse(Path.GetFileName(d), NumberStyles.None, CultureInfo.InvariantCulture, out var id) && id != 0)
                    apps.Add(id);
            }
        }
        catch { }
        return apps;
    }

    public static async Task<(List<SnapshotApp> Apps, string? Error)> ListAppsAsync(
        string accountId, string cloudRoot, CancellationToken cancel = default)
    {
        var r = await RunAsync(new[] { "snapshot-apps", accountId, cloudRoot }, TimeSpan.FromSeconds(30), false, cancel);
        if (!r.Ok) return (new List<SnapshotApp>(), r.Error);

        var apps = new List<SnapshotApp>();
        if (r.Json is { } root && root.TryGetProperty("apps", out var arr) && arr.ValueKind == JsonValueKind.Array)
        {
            foreach (var o in arr.EnumerateArray())
            {
                long id = Int(o, "app_id");
                if (id <= 0 || id > uint.MaxValue) continue;
                apps.Add(new SnapshotApp(accountId, (uint)id, (int)Int(o, "count"),
                    Int(o, "latest_created"), Int(o, "disk_bytes")));
            }
        }
        return (apps, null);
    }

    public static async Task<(List<Snapshot> Snapshots, long DiskBytes, string? Error)> ListAsync(
        string accountId, uint appId, string cloudRoot, CancellationToken cancel = default)
    {
        var r = await RunAsync(new[] { "snapshot-list", accountId, Num(appId), cloudRoot },
            TimeSpan.FromSeconds(30), false, cancel);
        if (!r.Ok) return (new List<Snapshot>(), 0, r.Error);
        long diskBytes = r.Json is { } top ? Int(top, "disk_bytes") : 0;

        var list = new List<Snapshot>();
        if (r.Json is { } root && root.TryGetProperty("snapshots", out var arr) && arr.ValueKind == JsonValueKind.Array)
        {
            foreach (var s in arr.EnumerateArray())
            {
                var id = Str(s, "id");
                if (string.IsNullOrEmpty(id)) continue;
                var files = new List<SnapshotFile>();
                if (s.TryGetProperty("files", out var fa) && fa.ValueKind == JsonValueKind.Array)
                {
                    foreach (var f in fa.EnumerateArray())
                        files.Add(new SnapshotFile(Str(f, "name"), Int(f, "size"), Int(f, "ts")));
                }
                long fileCount = s.TryGetProperty("file_count", out _) ? Int(s, "file_count") : files.Count;
                list.Add(new Snapshot(id, Int(s, "created"), Int(s, "cn"), Str(s, "kind"), Str(s, "label"),
                    Str(s, "machine"), (int)fileCount, Int(s, "total_size"), files));
            }
        }
        // The CLI lists newest first; keep that even if it ever doesn't.
        return (list.OrderByDescending(s => s.Created).ToList(), diskBytes, null);
    }

    public static async Task<(bool Ok, bool SkippedDuplicate, string? Error)> CreateAsync(
        string provider, string accountId, uint appId, string cloudRoot, string label,
        CancellationToken cancel = default)
    {
        var args = new List<string> { "snapshot-create", provider, accountId, Num(appId), cloudRoot };
        var clean = CleanLabel(label);
        if (clean.Length > 0) args.Add(clean);
        // Taking a snapshot of the cloud copy downloads any blobs not yet stored,
        // and a rate-limited Drive backs off for up to ~30 s per request.
        var r = await RunAsync(args, TimeSpan.FromMinutes(5), true, cancel);
        if (!r.Ok) return (false, false, r.Error);
        bool skipped = r.Json is { } root && root.TryGetProperty("skipped_duplicate", out var sd) &&
                       sd.ValueKind == JsonValueKind.True;
        return (true, skipped, null);
    }

    public static async Task<(bool Ok, string? Error)> DeleteAsync(
        string accountId, uint appId, string snapshotId, string cloudRoot, CancellationToken cancel = default)
    {
        if (!IsValidId(snapshotId)) return (false, S.Get("Snapshots_InvalidSnapshot"));
        var r = await RunAsync(new[] { "snapshot-delete", accountId, Num(appId), snapshotId, cloudRoot },
            TimeSpan.FromSeconds(30), true, cancel);
        return (r.Ok, r.Ok ? null : r.Error);
    }

    /// <summary>A dry run (preview) or a real restore. A real restore has no timeout.</summary>
    public static async Task<RestoreResult> RestoreAsync(
        string provider, string accountId, uint appId, string snapshotId, string cloudRoot, bool dryRun,
        CancellationToken cancel = default)
    {
        if (!IsValidId(snapshotId))
            return FailedRestore(S.Get("Snapshots_InvalidSnapshot"), "snapshot_not_found", dryRun);

        var args = new List<string> { "snapshot-restore", provider, accountId, Num(appId), snapshotId, cloudRoot };
        if (dryRun) args.Add("--dry-run");
        // A dry run still reads the cloud state, which a rate-limited Drive
        // can stretch to minutes.
        var r = await RunAsync(args, dryRun ? TimeSpan.FromMinutes(3) : (TimeSpan?)null, !dryRun, cancel);
        if (r.Json is not { } root)
            return FailedRestore(r.Error, r.ErrorCode, dryRun);

        return new RestoreResult(
            r.Ok, r.Ok ? "" : r.Error, r.ErrorCode,
            Bool(root, "dry_run"), Bool(root, "steam_running"), Bool(root, "local_only"),
            Int(root, "new_cn"), (int)Int(root, "files"), (int)Int(root, "added"),
            (int)Int(root, "changed"), (int)Int(root, "removed"),
            Strings(root, "pre_restore_ids"), Strings(root, "warnings"),
            Bool(root, "session_active_elsewhere"));
    }

    private static RestoreResult FailedRestore(string error, string code, bool dryRun) =>
        new(false, error, code, dryRun, false, false, 0, 0, 0, 0, 0,
            Array.Empty<string>(), Array.Empty<string>(), false);

    /// <summary>Snapshot ids come from the CLI; refuse anything that could read as a flag.</summary>
    public static bool IsValidId(string id) =>
        !string.IsNullOrEmpty(id) && !id.StartsWith('-') && !id.Any(char.IsWhiteSpace);

    /// <summary>One line of plain text, never something the CLI could take for a flag.</summary>
    public static string CleanLabel(string? label)
    {
        if (string.IsNullOrEmpty(label)) return "";
        var clean = Regex.Replace(label, @"[\x00-\x1f\x7f]", " ");
        clean = Regex.Replace(clean, @"\s+", " ").Trim();
        clean = clean.TrimStart('-').Trim();
        if (clean.Length > 80) clean = clean.Substring(0, 80).TrimEnd();
        return clean;
    }

    public static string KindLabel(string kind) => kind switch
    {
        "auto" => S.Get("Snapshots_KindAuto"),
        "cloud" => S.Get("Snapshots_KindCloud"),
        "manual" => S.Get("Snapshots_KindManual"),
        "pre-restore" => S.Get("Snapshots_KindPreRestore"),
        "" => S.Get("Snapshots_KindSnapshot"),
        _ => kind
    };

    public static string FormatDate(long unixSeconds)
    {
        if (unixSeconds <= 0) return S.Get("Snapshots_UnknownDate");
        try
        {
            return DateTimeOffset.FromUnixTimeSeconds(unixSeconds).LocalDateTime
                .ToString("g", CultureInfo.CurrentCulture);
        }
        catch (ArgumentOutOfRangeException)
        {
            return S.Get("Snapshots_UnknownDate");
        }
    }

    // ── CLI plumbing ────────────────────────────────────────────────────

    private static readonly SemaphoreSlim _logLock = new(1, 1);

    /// <summary>
    /// Runs one snapshot command. Ok is true only when the CLI printed a JSON
    /// object with "success": true. Json is that object (also on failure, when
    /// there was one); Error is a user-facing message when not Ok.
    /// </summary>
    private static async Task<CliResult> RunAsync(IEnumerable<string> args, TimeSpan? timeout, bool audit,
                                                  CancellationToken cancel)
    {
        var argList = args.ToList();
        return await Task.Run(async () =>
        {
            string? cliPath;
            try
            {
                cliPath = EmbeddedCli.EnsureExtracted();
            }
            catch (Exception ex)
            {
                await LogAsync(argList, -1, "", "CLI extraction failed: " + ex.Message);
                return new CliResult(false, null, S.Format("Snapshots_CliLaunchFailed", ex.Message), "");
            }
            if (string.IsNullOrEmpty(cliPath) || !File.Exists(cliPath))
                return new CliResult(false, null, S.Get("Snapshots_CliMissing"), "");

            var psi = new ProcessStartInfo
            {
                FileName = cliPath,
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                // The CLI emits UTF-8 JSON (see CliUiCloudProvider).
                StandardOutputEncoding = Encoding.UTF8,
                StandardErrorEncoding = Encoding.UTF8,
                CreateNoWindow = true,
            };
            // ArgumentList quotes paths with spaces and labels correctly.
            foreach (var a in argList) psi.ArgumentList.Add(a);

            using var process = new Process { StartInfo = psi };
            try
            {
                process.Start();
            }
            catch (Exception ex)
            {
                await LogAsync(argList, -1, "", ex.Message);
                return new CliResult(false, null, S.Format("Snapshots_CliLaunchFailed", ex.Message), "");
            }

            var outputTask = process.StandardOutput.ReadToEndAsync();
            var errorTask = process.StandardError.ReadToEndAsync();

            using var timeoutCts = timeout.HasValue ? new CancellationTokenSource(timeout.Value) : new CancellationTokenSource();
            using var linked = CancellationTokenSource.CreateLinkedTokenSource(cancel, timeoutCts.Token);
            try
            {
                await process.WaitForExitAsync(linked.Token).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                try { process.Kill(entireProcessTree: true); } catch { }
                await LogAsync(argList, -1, "", "(stopped: timed out or cancelled)");
                return timeoutCts.IsCancellationRequested
                    ? new CliResult(false, null, S.Format("Snapshots_TimedOut", (int)timeout!.Value.TotalSeconds), "")
                    : new CliResult(false, null, S.Get("Snapshots_Cancelled"), "");
            }

            string output = (await outputTask.ConfigureAwait(false)).Trim();
            string errText = (await errorTask.ConfigureAwait(false)).Trim();
            int exitCode = process.ExitCode;

            JsonElement? json = ParseLastJsonObject(output);
            bool ok = false;
            string error = "", errorCode = "";
            if (json is { } root)
            {
                ok = root.TryGetProperty("success", out var sp) && sp.ValueKind == JsonValueKind.True;
                errorCode = Str(root, "error_code");
                if (!ok)
                {
                    error = Str(root, "error");
                    if (string.IsNullOrEmpty(error))
                        error = S.Format("Snapshots_CommandFailed", exitCode);
                }
            }
            else if (errText.Contains("Unknown command", StringComparison.OrdinalIgnoreCase))
                error = S.Get("Snapshots_NotSupported");
            else if (exitCode != 0)
                error = S.Format("Snapshots_CommandFailed", exitCode);
            else
                error = S.Get("Snapshots_Unreadable");

            // Changes to saves are always logged; reads only when something went wrong.
            if (audit || !ok)
                await LogAsync(argList, exitCode, output, errText);

            return new CliResult(ok, json, error, errorCode);
        }, CancellationToken.None);
    }

    // The whole of stdout is one JSON object; if a stray line ever precedes it,
    // the object is still the last line (it is printed compact).
    private static JsonElement? ParseLastJsonObject(string output)
    {
        foreach (var candidate in new[] { output, output.Substring(output.LastIndexOf('\n') + 1).Trim() })
        {
            if (candidate.Length == 0) continue;
            try
            {
                using var doc = JsonDocument.Parse(candidate);
                if (doc.RootElement.ValueKind == JsonValueKind.Object)
                    return doc.RootElement.Clone();
            }
            catch (JsonException) { }
        }
        return null;
    }

    private static async Task LogAsync(List<string> args, int exitCode, string stdout, string stderr)
    {
        try
        {
            var path = Path.Combine(SteamDetector.GetConfigDir(), "snapshots_cli.log");
            var sb = new StringBuilder();
            sb.Append('[').Append(DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss", CultureInfo.InvariantCulture))
              .Append("] ").Append(string.Join(' ', args)).Append(" (exit ").Append(exitCode).AppendLine(")");
            if (stderr.Length > 0) sb.AppendLine(stderr);
            if (stdout.Length > 0) sb.AppendLine(stdout.Length > 8192 ? stdout.Substring(0, 8192) : stdout);
            await _logLock.WaitAsync().ConfigureAwait(false);
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(path)!);
                var info = new FileInfo(path);
                if (info.Exists && info.Length > 1024 * 1024)
                    File.Move(path, path + ".old", overwrite: true);
                await File.AppendAllTextAsync(path, sb.ToString()).ConfigureAwait(false);
            }
            finally { _logLock.Release(); }
        }
        catch { /* logging is best effort */ }
    }

    private static string Num(uint v) => v.ToString(CultureInfo.InvariantCulture);

    private static string Str(JsonElement o, string name) =>
        o.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";

    private static bool Bool(JsonElement o, string name) =>
        o.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.True;

    // Accepts a JSON number or a numeric string.
    private static long Int(JsonElement o, string name)
    {
        if (!o.TryGetProperty(name, out var v)) return 0;
        if (v.ValueKind == JsonValueKind.Number)
        {
            if (v.TryGetInt64(out var l)) return l;
            if (v.TryGetDouble(out var d) && !double.IsNaN(d))
                return (long)Math.Clamp(d, long.MinValue, long.MaxValue);
        }
        if (v.ValueKind == JsonValueKind.String &&
            long.TryParse(v.GetString(), NumberStyles.Integer, CultureInfo.InvariantCulture, out var s))
            return s;
        return 0;
    }

    private static IReadOnlyList<string> Strings(JsonElement o, string name)
    {
        var list = new List<string>();
        if (o.TryGetProperty(name, out var a) && a.ValueKind == JsonValueKind.Array)
            foreach (var e in a.EnumerateArray())
                if (e.ValueKind == JsonValueKind.String) list.Add(e.GetString() ?? "");
        return list;
    }
}
