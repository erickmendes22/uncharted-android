# Android AOT CPU backend

CPU sources originate in ducvd89/Bloodborne-Android at
`b6d4cfb6972c84d4029f54765406ec143df3c30e`. The resume dispatcher and
fiber bridge use the adaptation from erickmendes22's Shadow of the
Colossus Android port. The Spider-Man port adds its existing loader ABI
and checks the exact guest bytes before replacing unsupported libc units.

The APK builds the game's AOT code locally with bb-recomp 1.3.0 from
ducvd89/Bloodborne-android-rebuild-tool. The tool and bundle are staged
by setting `SPIDER_AOT_TOOLCHAIN` to the extracted `android` directory
from that release. Configure CMake with `-DBB_SPIDER_AOT_ANDROID=ON`.
The APK contains the compiler and its license notices. Game files and
recompiled game units are generated outside the source tree and APK.
