# CloudRedirect

""Steam Cloud"" for 'lua' games.

This is a fork of
[crghofficial/cloudredirect](https://github.com/crghofficial/cloudredirect)
that adds 64-bit Linux Steam support and keeps the Windows version current,
based on upstream commit `4e81e492e4678c1d907fbeaef2625846f6afaad8`.
It retains upstream history and the MIT license; it is not an official upstream release.

> ****This software is experimental and under active development.**** The underlying techniques are fairly insane. What this software tries to do is nuts to attempt. This software could damage your save files and probably will! It could overwrite your saves, cause weird conflicts, make your saves disappear, make you cry. Back up any saves you care about before using this software.

But it probably won't. It's been very solid for a long time.

>****Do not use this if you do not actively want cloud saves for "lua" games. If all you care about is the Steam Cloud error, disable Steam Cloud in properties for that game.****

## What it does

First, some back story:

Once upon a time, there was a tool called SteamTools. SteamTools supported cloud saving, kind of.

Later, Valve patched the (sinful) thing SteamTools did to sync saves. Specifically, SteamTools rewrote requests to AppID 760, which is Steam Screenshots. It sent all Steam Cloud requests for non-owned AppIDs there. It did not create prefixes for each individual game, which means that each lua app shared the saves with all others. This can cause saves to conflict if multiple games use the same save file name. This also means that your saves are replicated in the `Steam/Userdata/<steamid>/<appid for lua game>` folder for each lua app.

It also did not support Steam AutoCloud games at all. It would simply show a fake success message for those games.

What _this_ tool does is redirect Steam Cloud requests for games that are injected to Google Drive/OneDrive/a local folder, including AutoCloud games. Everything is native inside the Steam Client, but the actual data is read/written to and from your cloud account. This was much harder to do than just redirecting read/write to an AppID that your account owns, but it was fun to make. It also is less likely to piss off Valve.

## How it works

CloudRedirect for Windows consists of a C++ DLL and a WPF companion app:

1. The companion app is used to copy the DLL to your Steam folder and let the user login to their cloud provider.
2. The DLL hooks Steam's internal cloud save RPC handlers via ~~vtable interception~~ black magic.
3. When a lua game attempts to read or write cloud save data, the DLL intercepts the calls and redirects it. If the game is owned, the game uses normal Steam Cloud as expected. If a lua is present that only unlocks DLC, the game will use normal Steam Cloud.
4. More dark magic occurs. Saves sync. Bytes flow. This all is visible in the Steam UI and looks identical to normal Steam Cloud functionality.

Same rough idea on Linux, but involving a flatpak application and a library that is loaded on steam startup instead. 
   
## Supported cloud providers

- **Google Drive**
- **OneDrive**
- **pCloud** - US and EU accounts. Saves go to a `CloudRedirect` folder in your pCloud drive.
- **Cloudflare R2**
- **S3-Compatible** - AWS S3, MinIO, Backblaze B2, Wasabi, DigitalOcean Spaces, and any self-hosted S3 server.
- **Local folder / mapped drive** - by request of literally one user.

With more to come over time. 

## Usage (Windows)

Grab the latest release from the [Releases page](https://github.com/Crapy/cloudredirect/releases).

Run the EXE. Pick your mode - STfixer mode for fixes to ST bugs, CloudRedirect mode for the good stuff. In Setup, hit 'Run All Patches'. Go to the Cloud Provider tab, select your provider. If it is a cloud provider, sign in to it.

That's it. Go launch Steam and watch the magic.

## Usage (Linux)

This build targets the 64-bit Linux Steam client. Install the native
archive produced by the Linux build below, with Steam closed. Python 3 is
required by the installer. Existing Headcrab injection paths remain usable;
the installer does not download or downgrade Steam.

These Steam builds have a binding profile, selected by the ELF build ID of
`steamclient.so`:

| Steam build | ELF build ID |
| --- | --- |
| `1794424036` | `4deee2e046585841fb7bbc19a90e4286754be04a` |
| `1797451042` | `59231c0966e57d25c829dcabf89450fca53f9b37` |

Other builds are rejected before hooks are installed. A Steam update may require
a new verified profile; see [binding evidence](docs/linux64-bindings.md) and
[Deck verification](docs/deck-verification.md). The live Deck checks below were
made with Steam build `1794424036`.

Build `8de3a14` passed all ten automated suites and live Steam Deck checks with
Deep Rock Galactic: Survivor. Gaming Mode gameplay produced four saves whose
SHA-256 hashes matched fresh Google Drive downloads, and playtime increased
from 542 to 544 minutes locally and in the provider. Normal Steam shutdown and
exit-time provider access completed without a new core dump or TLS error. The
installed app correctly reports its version and whether Steam is loaded.

Existing statistics and achievements were preserved. Fresh stat/achievement
capture remains unproven: the completed run produced no observable changed Steam
statistic or new unlock. Explicit RemoteStorage write/read/delete and
suspend/resume passed on the earlier candidate; suspend/resume has not been
repeated with the final build. The verification record identifies each tested
binary and the limits of these checks.

Set `DisableCloud: No` in the SLSsteam config and list the games to sync under
`AdditionalApps`. Use the private CloudRedirect companion app to configure
your provider, then restart Steam. Its deployment status and the CLI
`cloud_redirect_cli --diagnose --json` command distinguish files installed
on disk from hooks loaded in Steam.

The upstream Headcrab installer currently pins an older CloudRedirect binary.
Running it again can overwrite this build. Keep the archive and printed
rollback command so the native library and CLI can be restored as a matched pair.

## Save snapshots

CloudRedirect keeps a history of each game's saves on this device, so a bad
overwrite, a wrong choice in Steam's sync-conflict dialog or a broken save can
be undone.

- **When:** every time a game's saves sync (usually when you quit the game),
  CloudRedirect records the synced state. If that sync replaces a save another
  device uploaded, that save is kept too. Saves that couldn't be uploaded are
  recorded as "Not uploaded yet".
- **When an upload fails:** the save stays on this device, and CloudRedirect
  sends it later by itself: the next time Steam checks the game, for example when
  you start it, or together with the game's next save. If another device saves
  first, that save wins and is downloaded here; this device's save remains as a
  "Not uploaded yet" snapshot that you can restore. The same goes if Steam, the
  computer or the disk fails halfway. While another program keeps CloudRedirect's
  own files in use, or the disk is full, Steam can say that it couldn't sync: your
  saves stay as they are, and are synced once that is over.
- **Where:** in `snapshots/` next to the local save cache
  (`~/.config/CloudRedirect/snapshots` on Linux, `<Steam>\cloud_redirect\snapshots`
  on Windows). Identical files are stored once. Snapshots are local to the
  device; they are not uploaded.
- **How many:** the newest 30 automatic snapshots per game. Set
  `"snapshot_keep"` in `config.json` (0 turns automatic snapshots off, up to
  1000), or use the setting on the Snapshots page of either app; it applies
  after Steam restarts. Snapshots you take yourself and the "Before restore"
  snapshots are never deleted automatically.
- **Restoring:** quit Steam completely, then restore from the Snapshots page of
  the Windows or Linux app, or with
  `cloud_redirect_cli snapshot-restore <provider> <account_id> <app_id> <snapshot_id> <cloud_root>`
  (`snapshot-list` shows the ids; `--dry-run` previews the change). The current
  saves are first kept as "Before restore" snapshots, so a restore can be undone.
  The snapshot becomes the newest cloud save; start Steam and launch the game to
  download it. If Steam reports a sync conflict, choose the Cloud save.
- "Remove All Data" in the Linux app also deletes the snapshots.

## Building from source (Windows)

### Prerequisites

- Visual Studio 2022 (or Build Tools) with the C++ and .NET 8 workloads
- CMake 3.20+

### Build

```bash
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

This builds both the C++ DLL (`build/Release/cloud_redirect.dll`) and publishes the WPF app (`ui/bin/publish/CloudRedirect.exe`). The DLL is automatically embedded into the executable.

Or don't build it? Building Windows apps is pain.

## Building from source (Linux)

Current Linux Steam uses a 64-bit client. The old 32-bit library cannot load
into it, and recompiling the old hooks with `-m64` is not sufficient: the
client's internal structures and instructions also changed.

Use Docker with Linux containers, Bash, and Git. On Windows, run the following
from WSL with Docker Desktop's WSL integration enabled:

```bash
bash scripts/build-linux64.sh
```

This builds inside a digest-pinned Valve Steam Runtime 3 SDK (glibc 2.31),
checks the SHA-256 of Frida Gum 17.26.2, curl 8.23.0, and OpenSSL 3.5.9,
builds static dependencies with hidden symbols, runs CTest, and packages
`dist/cloudredirect-linux-x86_64.tar.gz`. It also checks the resulting ELF
architecture and glibc requirement. Set `CR_BUILD_JOBS=8` to adjust parallelism.
Downloads and build outputs are ignored by Git; no Steam binaries or cloud
credentials belong in the repository.

Docker bind-mount ownership can prevent Git from reading the checkout inside
the container. The tested `8de3a14` build used the command below, with trust
limited to `/work` for that container process. It also supplies the host Git
revision explicitly, keeping the binary version and archive timestamp tied to
the source checkout. Run from a clean checkout; for an exact source reproduction
of the tested build, use commit `8de3a14`.

```bash
test -z "$(git status --porcelain)" || exit 1
cr_build_commit=$(git rev-parse --short=7 HEAD)
docker run --rm --platform linux/amd64 \
  --mount "type=bind,src=$PWD,dst=/work" --workdir /work \
  --env CR_BUILD_JOBS=8 \
  --env GIT_CONFIG_COUNT=1 \
  --env GIT_CONFIG_KEY_0=safe.directory \
  --env GIT_CONFIG_VALUE_0=/work \
  registry.gitlab.steamos.cloud/steamrt/sniper/sdk@sha256:bb30053d3cd19d35c76ae69b2790dbaa1430448006f8240cb6d7e723f2d1940e \
  bash scripts/build-linux64-container.sh "-DCR_GIT_SHA=$cr_build_commit"
```

This does not change the host's Git configuration. The shorter wrapper also
accepts `-DCR_GIT_SHA`, but without container-local Git trust the archive
timestamp falls back to zero. Supply the current revision on each release build
so an older CMake cache cannot retain a previous version override.

The archive contains a matched `cloud_redirect.so` / `cloud_redirect_cli`
pair, its installer, checksums, and dependency licenses. For an existing
Headcrab installation, extract it on the Deck and run:

```bash
bash install-linux64.sh --artifacts .
```

Keep Steam closed during deployment. The installer preserves provider settings
and save data. Restart Steam afterward and use `cloud_redirect_cli --diagnose --json`
to check loading; a launcher's printed "Loaded" message alone does not verify hooks.
Do not rerun an upstream installer that replaces the custom library with its
older release.

This Linux port supports x86_64 Steam only. CMake rejects 32-bit toolchains and
`-DLINUX_32BIT=ON` rather than producing a library for the wrong Steam client.

The companion Flatpak uses the regular application ID
`org.cloudredirect.CloudRedirect`, so it replaces the CloudRedirect Flatpak.
Remove the installed copy and its `cloudredirect` update repository first;
otherwise `flatpak update` (and Discover) would put that repository's build
back. Settings in `~/.config/CloudRedirect` and app data are kept:

```bash
flatpak uninstall --user org.cloudredirect.CloudRedirect
flatpak remote-delete --user cloudredirect   # if present
flatpak install --user --bundle cloudredirect-X.Y.Z.flatpak
```

Use `--system` instead of `--user` if CloudRedirect was installed system-wide
(`flatpak list --app --columns=application,installation`).

To build it, copy the matched pair from the native build and build on a native
Linux filesystem (Flatpak Builder does not support a Windows/WSL shared mount):

```bash
cp build-linux64/cloud_redirect.so build-linux64/cloud_redirect_cli flatpak/
bash flatpak/build.sh
version=$(sed -n 's:.*<ReleaseVersion>\(.*\)</ReleaseVersion>.*:\1:p' Version.props)
bundle=dist/cloudredirect-$version.flatpak
flatpak build-bundle ~/.local/share/flatpak/repo "$bundle" org.cloudredirect.CloudRedirect
sha256sum "$bundle" | cut -d' ' -f1 > "$bundle.sha256"
```

The script checks for Flatpak Builder and KDE runtime/SDK 6.10.

The app updates itself from this repository's
[releases](https://github.com/Crapy/cloudredirect/releases). On start it looks
for the newest release (not a draft or prerelease) tagged `vX.Y.Z` above its own
version that has a `cloudredirect-X.Y.Z.flatpak` asset, and offers to
install it. Attach the `.sha256` file too: when a release has one, the app
refuses a download that does not match it. The update installs over the current
app with `flatpak install --user --bundle` and keeps its settings and data;
redeploy the native library from the Setup tab afterward, with Steam closed.

This checkout retains upstream history and its MIT license. The `upstream`
remote is configured for fetching with pushes disabled; no `origin` is set.
After creating your private GitHub repository, add its URL as `origin` and push
this branch. Do not add dependency caches, build outputs, Steam binaries,
credentials or save backups to Git.

## Contibuting

CloudRedirect is open source. I welcome PRs. I love PRs.

I don't _love_ downstream forks. You have a right to fork and do what you want, but if you make something useful, if you fix issues...I'd much prefer they be sent upstream! Help me help you! If you identify a problem/add a provider/improve the tool in any way, please consider submitting your changes as a PR, rather than keeping them in a downstream fork.
