# Marble-side integration of iauth (what was done and how to reproduce)

Reference only: tested as RAM-only `fastboot boot` candidates on D83 / iOS 27.3.1 (24C101). Sign-in and App Store download were **not** verified end to end.

## 1. Build iauth for iOS (macOS host)
1. Clone `tiann/iauth` (tested at `9699c12`, v0.8.0 + 2 commits). Needs Xcode with an iPhoneOS SDK; `build_deps.sh` fetches/builds deps (a small local tweak to it was needed for the host toolchain).
2. Apply `iauth-marble-9699c12.patch` (`git apply`). It: moves the default root (`jbroot.h`) off `/var/jb` to a marble path (`/private/var/ngpu/iauth`, overridable with `IDROID_JB_ROOT`); replaces ElleKit-based C hooks with `DYLD_INTERPOSE` in `function_hooks.mm`; adjusts `auth_compat.mm`, `idroid_nacd.mm`, `daemon_setup.h`.
3. `./build.sh` gives `AuthCompat.dylib`, the daemons `idroid-anisetted` (127.0.0.1:6969), `idroid-nacd` (:19836), `idroid-fairplayd` (:6968), and the iAuth importer app (IPA).

## 2. Inject AuthCompat via the dyld policy
In `package/runtime/MarbleUiPolicy27.c` (see `MarbleUiPolicy27-reference.patch`; it was made against an older tree and will not apply cleanly, port it by hand):
- add `iauth_executable(path)`: match the basename against the process list `akd accountsd appleaccountd cdpd cloudd apsd ind identityservicesd familycircled mobileactivationd appstored installd amsaccountsd itunesstored amsengagementd storekitd jetpackassetd weatherd Preferences AppStore AuthKitUIService AuthenticationServicesUI AuthorizationPromptService MobileStore Weather Stocks Music`;
- allow these in `native_marble_ui_dyld_policy` (`... && !iauth_executable(path)` in the early return);
- in `native_marble_ui_environment` append `/usr/lib/AuthCompat.dylib` to `DYLD_INSERT_LIBRARIES`, after `MarblePhoneUI.dylib` and `UniXNUAppSync.dylib` when those also apply.

Caveat in the reference patch: for `Preferences` it *replaced* the existing `FEATUREFLAGS_DISABLED=WiFiKit/WiFiUIStatus` return. Do not do that; keep the flag and add the dylib through the combined path instead.

## 3. Ship the binaries
Put `AuthCompat.dylib` at `/usr/lib/AuthCompat.dylib` (plus `AuthCompat.plist`) and the daemons under `/private/var/ngpu/iauth/usr/libexec/` via `runtime.gpuaddon`. Add one `org.unixnu.iauth.*` launchd job per daemon (RunAtLoad, KeepAlive, root) to the merged launchd cache. Mach-O cdhashes in the addon are added to the owner trust cache automatically (`addon_hashes()`).

## 4. Still to verify / open
- Daemons actually start and listen on the ports above.
- Apple Account sign-in + 2FA, App Store browse/download/install.
- Software AKS (no SEP): keychain remapping may be insufficient.
- Private API drift between 24B156 (iauth upstream target) and 24C101.
- Encrypted apps need FairPlay authorization imported from the same account (`.fpauth` from an Apple Silicon Mac). Never commit these files.
