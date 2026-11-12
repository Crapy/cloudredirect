# Steam Deck verification

Target: SteamOS 3.9.5, Linux x86-64 Steam build `1794424036`,
`steamclient.so` build ID `4deee2e046585841fb7bbc19a90e4286754be04a`.

The original CloudRedirect library and CLI were ELF32 and were not mapped into
the running ELF64 Steam client. SLSsteam remained loaded.

## Before deployment

- Preserve the existing installation, launcher, configuration and selected game
  saves in a private backup on the Deck. Credentials and saves stay outside this
  repository.
- Verify no game is running, then request Steam's normal shutdown.
- Install both native artifacts together using `tools/install-linux64.sh`.
- Retain the printed rollback command. Run rollback only while Steam is closed.

## Runtime acceptance checks

Compilation and a startup notification do not establish feature completion.
Run `cloud_redirect_cli --diagnose --json` and verify the exact installed library
is mapped into Steam, the observed build matches the supported profile, and all
requested hook groups are ready. Inspect the initialization log for failures.

For Deep Rock Galactic: Survivor (app `2321470`):

1. Record hashes and timestamps of the backed-up saves, local metadata and cloud
   inventory. Confirm the intended save slot loads before changing gameplay.
2. Play a short session, save normally and quit. Verify AutoCloud's launch and
   exit RPCs complete, the changed save reaches the provider, and a download to
   an isolated directory matches the uploaded content.
3. Verify recorded playtime increases, the session closes, and live Steam UI
   playtime is refreshed. Check achievement/stat capture and provider persistence
   against actual game changes without fabricating unlocks.
4. Exercise explicit RemoteStorage RPCs with a uniquely named temporary file;
   read back exact content and remove only that test file.
5. Restart Steam and verify the persisted save/stat/playtime data remains valid.
6. Repeat startup and a save cycle in Gaming Mode. Suspend/resume, verify Steam
   and synchronization recover, then perform a clean shutdown.
7. Verify installation rollback and reinstallation preserve settings and saves.

## Recorded results

- Backed up the original native pair, launcher, configuration, game userdata and
  Proton save files on the Deck. Backup archive integrity was rechecked before
  deployment. Recorded SHA-256 baselines for 15 game save files.
- Requested normal Steam shutdown and verified no Steam/game process remained.
- Installed the smoke pair, rolled it back, and verified SHA-256 equality of
  both original binaries and the original launcher. Reinstalled the smoke pair.
- On the actual Deck, `--diagnose --json` correctly reported both artifacts as
  `x86_64`, state `installed`, `loaded=false`, `ready=false` while Steam was closed.
- Downloaded the selected game's existing Google Drive data to a separate backup
  directory: 18 blobs downloaded, cloud change number 21, 15 files in the cloud
  state. The standalone provider CLI operation returned success and exited.
- The smoke pair loaded into the actual Steam process with the expected build
  ID. Diagnostics reported `ready=true` and cloud/statistics/playtime hooks ready.
  Both transport vtables and Gum observers installed; the live playtime observer
  captured the native CUser for the current account.
- Steam requested the game's statistics through the new bindings; CloudRedirect
  returned its stored schema and six statistics. The stored snapshot contained
  six achievement blocks. Provider persistence preserved that existing state;
  no new achievement unlock was fabricated or demonstrated by this read check.
  Seed processing completed.
- After the initial startup, before the gameplay test, all 15 original game save
  hashes still matched the backup.
- A normal user gameplay/save/quit session changed four save files. Those files
  reached the configured provider, and a subsequent download into an isolated
  directory matched all four local files byte-for-byte by SHA-256. This is a
  verified save roundtrip for that session, rather than just a successful upload
  response.
- The same session increased recorded playtime from 540 to 541 minutes. The
  native live-playtime response was applied without restarting Steam.
- The migration-repair native pair restarted successfully and diagnostics reported
  `ready=true`. The installed library SHA-256 was
  `1f4700b507274d2db324dedbc3e853d5967d2e8162705d2633921e5cc45964c3`.
- The migration repair was verified on the live Deck and provider. The
  old cloud snapshot included 148 stale Linux minutes in
  `__migrated_localconfig`, producing 689 minutes. After seed processing and the
  resulting upload completed, an independent provider download matched the
  local total of 541 minutes, with Linux reconciliation revision 1 and a zero
  residual. Existing statistics and achievement data matched exactly. The first
  download preceded seed completion and still contained the old value; local
  reconciliation is persisted before the coalesced seed upload finishes.
- The same native pair handled a 106-byte unique-file RemoteStorage upload in
  the verified app `2321470` context through `ClientBeginFileUpload`, upload and
  commit. An independent provider download matched the payload exactly. The
  helper subsequently read the exact payload through RemoteStorage and deleted
  the probe successfully, with effective app ID `2321470` checked before both
  operations. Provider-side deletion was subsequently confirmed at `00:41:57`:
  the Google Drive probe blob was removed. The earlier accidental app `480`
  probe was checked against its known payload and only that unique test file
  was removed.
- Installed the corresponding private Flatpak with bundle SHA-256
  `7c70de595755b08846db674677146465b57d63e95e31c30f8cb932e6b574857c`.
  Launching it in the correct graphical session produced a screenshot showing
  `Ready`, matching the host diagnostic state. Earlier companion UI (`00:35:26`)
  and Spectacle (`00:41:46`) launches from SSH lacked the correct display
  environment and aborted during Qt platform initialization; those failed GUI
  launches are distinct from the Steam shutdown crash below.
- Gaming Mode loaded that same native library and diagnostics reported ready.
  The user reported that switching modes, suspending/resuming, loading the
  latest progress and quitting the game appeared to work correctly. The OS
  journal independently recorded suspend and resume at `00:38:34`. The following
  normal game session (`00:38:55` to `00:39:15`) closed, applied live playtime of
  542 minutes, and completed synchronization at cloud change number 26.
- A separate startup hang was traced with GDB to SLSsteam's online updater:
  `Updater::init` entered synchronous libcurl/DNS work from `la_objopen` while
  the dynamic loader lock was held. This is separate from CloudRedirect's
  original ELF32/ELF64 incompatibility. The user approved backing up SLSsteam's
  configuration and setting `SafeMode: no`. Subsequent native startup, Gaming
  Mode and suspend/resume checks passed as described above.
- A Steam shutdown crash was reproduced in the tested `1f4700b5...` native
  library. Requesting normal Steam shutdown at `00:45:10` terminated Steam with
  `SIGABRT`. The symbolized CloudRedirect/Gum stack shows a Gum transaction
  attempting to patch hook memory during teardown after Steam had unmapped
  `steamclient.so`. Earlier smoke crashes at approximately `00:01`, `00:02` and
  `00:15` follow the same path. This crash was subsequently fixed and checked on
  the Deck with the `9295f56` candidate described below.
- A separate `gamescope` process crashed during a mode change at approximately
  `00:41`. Its stack ran through libseat and libsystemd/sd-bus with assertion
  `(size_t) k <= need - bus->rbuffer_size` in `bus-socket.c:1458`. This is a
  different process and stack from the injected Steam shutdown abort. The
  available trace does not establish its root cause or prove an upstream fault.
  A separate September 7 report in
  [ValveSoftware/SteamOS issue 2474](https://github.com/ValveSoftware/SteamOS/issues/2474)
  contains the same libseat/sd-bus assertion on a beta client; this is matching
  evidence, not proof of a shared cause or an official fix.

## Shutdown-fix candidate `9295f56`

- The matched native build reports version `2.6.6+9295f56`; all nine automated
  test suites passed. Its library SHA-256 is
  `645643342bedd8d933c0bf9a9e06ae6fc7b4baf9a1587047d4590101acf34db5`.
- On the Deck, the installer rollback restored the previous `1f4700b5...`
  library exactly, and the new matched pair was reinstalled. All 16 recorded
  configuration/save-file SHA-256 hashes remained unchanged.
- After restart, the new native pair reported ready at `00:58:22`. A requested
  normal Steam shutdown at `00:59:42` completed: no Steam process remained and
  no new core dump appeared. The cleanup path recognized unmapped Steam hook
  targets and avoided the Gum patch transaction that caused the earlier abort.
- A matched private Flatpak was built with SHA-256
  `188828e2b74b766abbfbc2b557e3de6eec7df0a28a45b257dce570b0660c0c86`.
  Re-importing the exported bundle verified the embedded native hashes, private
  app identity, version and license files. This records packaging validation;
  it does not assert a new on-device UI check of that bundle.
- Shutdown exposed a separate TLS failure: the exit-time provider operation
  returned curl error 35. A network-free reproduction against the pinned static
  OpenSSL build confirmed automatic crypto cleanup running before
  CloudRedirect's final network flush. The fix and production regression test
  are included in `8de3a14`, verified below.
- Gaming Mode, suspend/resume and the user gameplay roundtrip above were
  exercised with `1f4700b5...`; they have not been repeated against `9295f56`.

## Runtime-tested build `8de3a14`

- Version `2.6.6+8de3a14` includes both shutdown fixes and the string
  statistic-type fallback. All ten automated test suites passed, including the
  real Gum unmap/exit tests and the pinned static TLS lifecycle regression.
- Deployed library SHA-256:
  `0daa1115656c4ec0a33c42f6c81bbda7e013dbb1dd5e8858c62f25fd21dce8c3`.
  Matching CLI SHA-256:
  `017eb6ded4f0287310309ac19fce4dd8c7d179295ab5d2fce1131d23fd1e2440`.
- Desktop Steam reported ready at `01:07:13`; seed processing completed at
  `01:07:55`. Normal shutdown ran from `01:08:30` to `01:08:36`. Logs recorded
  stopped Gum state retained for unmapped targets, four applications flushed,
  a successful Google Drive statistics GET during exit at `01:08:35`, all
  workers joined, and shutdown complete. There were no TLS errors, remaining
  Steam processes, or new core dumps since the `01:08:25` test baseline.
- The preceding failed TLS request had not changed the provider's 542-minute
  total or statistics/achievement data; no data loss was observed.
- Installed private Flatpak SHA-256:
  `005fa49d68fb819aa17d3005259d802d15ec58274af56604f7a0e61012b132a3`.
  Its OSTree app commit is
  `46d3c8ed6f3b162a8ad6afc49d7f4579ebb9eff2682b16e2070f1074c64d5782`.
  Bundle re-import verified the exact native pair, UI version, private app ID
  and notices. On-device screenshots showed `2.6.6+8de3a14`, `Installed, not
  loaded` while Steam was closed, and the provider as authenticated. The earlier
  loaded-state screenshot showed `Ready`; the two states are not conflated.
- A guarded attempt to inspect new statistic/achievement capture resolved to
  effective app `480` in Desktop Mode. The helper refused all storage/statistic
  access in that context and made no changes. It is not evidence of a new
  achievement or game statistic being captured.
- Returned to Gaming Mode with Steam running under `-gamepadui`. Diagnostics
  confirmed version `2.6.6+8de3a14`, the exact `0daa1115...` installed library,
  and ready cloud, statistics and playtime hooks. No new core dump appeared
  from the `01:08:25` baseline through this mode transition.
- The user completed a normal Gaming Mode run from `01:11:50` to `01:14:25`
  with this final build. Playtime increased from 542 to 544 minutes and the
  live Steam UI response was applied. Synchronization reached cloud change
  number 28. An isolated Google Drive CLI download succeeded; all four active
  slot-1 save files matched the provider downloads by SHA-256. Provider playtime
  matched the local 544 minutes, and all statistics/achievement data matched.
  No new core dump appeared through the run.
- That run did not demonstrate a changed Steam statistic or new achievement.
  Steam's statistics log reported that `StoreUserStats` needed no upload;
  `DiveCount` remained zero and the six statistics/six achievement blocks were
  unchanged. The game's achievement attempt concerned an already-unlocked
  Scout achievement.
- A subsequent guarded SDK probe verified effective app `2321470` before both
  checks. `RequestCurrentStats` returned success. Reading and setting the
  unchanged `DiveCount` value of zero, then calling `StoreStats`, also returned
  success, but no corresponding new callback or emission was observed. This
  neither establishes fresh capture nor demonstrates a port failure; no game
  statistic or achievement value was advanced by the probe.

## Verification limits

- Final Gaming Mode startup and gameplay/save roundtrip passed. The recorded
  suspend/resume used the earlier `1f4700b5...` build and has not been repeated
  with `8de3a14`.
- Fresh natural achievement/stat capture remains unproven: the completed run
  produced no observable changed Steam statistic or newly earned achievement.
  The preserved six-statistics/six-block snapshot, unchanged-value SDK probe
  and playtime changes do not establish this path or all merge semantics.
- The installer rollback/reinstallation passed for `9295f56`, preserving the
  recorded configuration and saves. The final deployed artifact hashes are
  recorded above.
- Google Drive was the live provider tested. Other providers and other Steam
  builds are not covered by these live checks. Recheck the separate gamescope
  failure if it recurs; its cause remains unproven.

The loading failure and both reproduced CloudRedirect shutdown defects have
passed live regression checks. This record distinguishes those results from
the manual scenarios that remain untested.
