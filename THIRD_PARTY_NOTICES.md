# Linux native build dependencies

The reproducible Linux64 build pins the following dependencies. Downloaded
sources and compiled archives stay in the ignored `deps/` directory, not Git.

| Dependency | Version | Source | License |
| --- | --- | --- | --- |
| Frida Gum C devkit | 17.26.2 | https://github.com/frida/frida/releases/tag/17.26.2 | wxWindows Library Licence 3.1; see the accompanying COPYING and COPYING.LIB |
| curl | 8.23.0 | https://github.com/curl/curl/releases/tag/curl-8_23_0 | curl license; accompanying curl-COPYING.txt |
| OpenSSL | 3.5.9 | https://github.com/openssl/openssl/releases/tag/openssl-3.5.9 | Apache License 2.0; accompanying OpenSSL-LICENSE.txt |

Frida's prebuilt C devkit also embeds supporting libraries. Their pinned
source revisions are recorded by the release's
[wrap files](https://github.com/frida/frida-gum/tree/17.26.2/subprojects):

| Component | Source revision | License |
| --- | --- | --- |
| [GLib](https://github.com/frida-forks/glib) | f11db6352345ad21deb5f5783bb988bfca2a3d85 | LGPL 2.1 or later |
| [Capstone](https://github.com/frida-forks/capstone) | f919a03a5417e1c7ea3af7035225073437030ef2 | BSD; LLVM license |
| [libdwarf](https://github.com/frida-forks/libdwarf) | 9ac8cc22cab54d72cb355a44e85db716a7006f47 | LGPL 2.1; BSD portions |
| [libunwind](https://github.com/frida-forks/libunwind) | 733d7d1c73f3512d2a50add2337157fa385a7e6e | MIT |
| [libffi](https://github.com/frida-forks/libffi) | 5cca756802a5d27988e7f9973e1299f684cfeff7 | MIT |
| [PCRE2](https://github.com/frida/pcre2) | 683059230e4894342bb19f2776f0e50c757fde17 | BSD; included third-party notices |
| [XZ / liblzma](https://github.com/frida-forks/xz) | 68289232393af1ff1756bcf05164cedfd792df59 | BSD Zero Clause |
| [zlib](https://github.com/frida/zlib) | b910f805561e24a7a25521de438c82942cd7885b | zlib license |

Retain the supplied licenses when redistributing a native archive. Complete
CloudRedirect source and build scripts permit rebuilding/relinking against
modified dependencies; do not remove that capability when redistributing.

The build environment is Valve's Steam Runtime 3 (sniper) SDK, pinned by its
container digest in `scripts/build-linux64.sh`. It is a build tool and is not
included in the distributed archive. No Steam client binaries are included.
The SDK's GCC 14.2 static C++ runtime is linked under GPLv3 with the GCC
Runtime Library Exception; the package includes its copyright/exception
document and GPLv3 text.
