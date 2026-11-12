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
- A reproducible Steam shutdown crash remains in the tested `1f4700b5...` native
  library. Requesting normal Steam shutdown at `00:45:10` terminated Steam with
  `SIGABRT`. The symbolized CloudRedirect/Gum stack shows a Gum transaction
  attempting to patch hook memory during teardown after Steam had unmapped
  `steamclient.so`. Earlier smoke crashes at approximately `00:01`, `00:02` and
  `00:15` follow the same path. Successful startup and game save/quit checks do
  not establish a clean Steam shutdown; the shutdown fix and its live regression
  test are still pending.
- A separate `gamescope` process crashed during a mode change at approximately
  `00:41`. Its stack ran through libseat and libsystemd/sd-bus with assertion
  `(size_t) k <= need - bus->rbuffer_size` in `bus-socket.c:1458`. This is a
  different process and stack from the injected Steam shutdown abort. The
  available trace does not establish its root cause or prove an upstream fault.

Automated native, hook, installer and UI checks are recorded by the build/test
tools. The live results above distinguish the earlier smoke tests from checks
of the exact migration-repair pair identified by SHA-256. That pair has a
confirmed shutdown defect and is not a completed release. A subsequent narrow
schema-parser fix adds fallback support for string statistic types when a schema
omits numeric `type_int`; it also requires its final build and deployment checks.
The recorded live results precede these fixes and do not demonstrate a new
natural achievement unlock or every statistic merge type.

## Remaining acceptance checks

- Fix and regression-test the confirmed hook-teardown abort. On the Deck, check
  that a requested normal Steam shutdown exits without a new abort/core dump,
  then verify restart and hooks ready. Repeat the relevant mode-change checks
  and inspect the separate gamescope failure if it recurs.
- Build and test the shutdown and string statistic-type fixes, package the
  resulting matched native pair and private Flatpak, then confirm the deployed
  artifact's identity and readiness. Recheck the private UI's displayed status
  against that rebuilt pair.
- A new natural achievement/stat change remains untested. The preserved
  six-statistics/six-block snapshot and playtime changes do not demonstrate a
  newly earned achievement or all statistic merge semantics.
- Recheck rollback/reinstallation of the final pair while Steam is closed,
  preserving configuration and saves. The earlier smoke-pair rollback passed.

Verification is still in progress. Do not label the final release complete until
the outstanding checks have either passed or are explicitly reported as untested.
