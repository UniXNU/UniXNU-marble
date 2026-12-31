# App Store / Apple Account on marble (iauth) - handoff

Status: **experimental, not integrated in this repo yet.** This directory hands over what has been learned so far so others can continue.

- `PORT-PLAN.md` - feasibility assessment and the full change list (marble-side runtime hooks, launchd jobs, trust cache, dyld policy).
- `MARBLE-INTEGRATION.md` - step-by-step: build iauth, dyld injection, shipping binaries, open items.
- `MarbleUiPolicy27-reference.patch` - the dyld-policy change as tested (older tree; port by hand).
- `iauth-marble-9699c12.patch` - local changes to [tiann/iauth](https://github.com/tiann/iauth) (GPL-3.0-or-later) at `9699c12`, touching `jbroot.h`, `function_hooks.mm` (DYLD_INTERPOSE instead of ElleKit), `auth_compat.mm`, `idroid_nacd.mm`, `daemon_setup.h`. Apply with `git apply` inside an iauth checkout.

## How it is meant to work
iauth supplies three local daemons (anisetted, nacd, fairplayd) and `AuthCompat.dylib`, which is injected into akd/accountsd/appstored/Settings/AppStore etc. On marble the dylib is injected through the existing `DYLD_INSERT_LIBRARIES` policy in `package/runtime/MarbleUiPolicy27.c`, the binaries ship in `runtime.gpuaddon` under `/private/var/ngpu/iauth`, and the daemons are merged into the launchd cache as `org.unixnu.iauth.*` jobs.

## Not done / open
- Marble-side integration code is not committed (policy list, addon packing, launchd merge, board.toml switch).
- Unverified end to end: Apple Account sign-in, 2FA, App Store download, FairPlay import on 24C101/D83.
- Software AKS (no SEP): keychain remapping may be insufficient.

## Cautions
- iauth is GPL-3.0-or-later; keep it as a separate add-on unless the repo license allows merging.
- Signing in to iCloud on non-Apple hardware may lock the account; test with a throwaway account only.
- Never commit `.fpauth`, FairPlay credentials, `identity.json`, or logs containing account data.

