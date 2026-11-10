# Optional app install shortcuts

Paper Pro and Paper Pro Move include a small, ordinary `AppStarters` APK with
two launcher aliases: **Install F-Droid** and **Install EinkBro**. No F-Droid or
EinkBro APK is redistributed in the payload. There is no resident service,
boot receiver, updater, analytics or host-control permission. InkLauncher gives
the aliases a default position and lets their labels wrap on narrow grids.
The helper is a non-privileged preinstalled product app, so the E-Ink Center's
user-app memory budget does not retire it while Android's permission or package
installer activities are returning a result.

Opening an alias shows the app, licence information, a locally readable full
GPL v3 text and the official download/source addresses. Download requires an
unchecked-by-default consent checkbox, plus Android's ordinary per-source
installation permission. Android's package installer still asks for final
installation approval. Existing app data is kept. Successful installation
removes the corresponding helper alias; the actual app remains on Home.

**Remove shortcut permanently** asks for confirmation, then disables only that
alias through PackageManager's per-user component state. This is independent of
launcher layout/preferences and survives restarts and package updates while the
Android user data is retained. It never uninstalls either third-party app. No
startup path re-enables an alias. Android data/user reset restores defaults;
an intentional administrator `pm enable` can also override the opt-out.
Removal uses Android's synchronous persistence flag on a background thread;
the popup acknowledges completion only after the disk-write call returns. This
avoids the ordinary ten-second deferred-write window before a quick stock switch.

## Why EinkBro

The browser shortcut offers [EinkBro](https://github.com/plateaukao/einkbro), a
GPL-3.0-or-later browser designed for E Ink screens. It renders through the
Android System WebView that both tablets already ship and exercise. A browser
that carries its own Chromium engine, such as the previously offered Cromite,
needs an OpenGL ES 3 context for its GPU process and has no ES 2 fallback; the
Paper Pro's GC600 GPU provides OpenGL ES 2 only, so such a browser cannot stay
running there. An already installed third-party browser is not removed or
changed by a port update; only the offered shortcut differs.

## Official sources and trust

- F-Droid: <https://f-droid.org/F-Droid.apk>, the project's recommended stable
  download endpoint (not a scraped beta/version list).
- EinkBro ARM64: <https://github.com/plateaukao/einkbro/releases/latest/download/app-arm64-v8a-release.apk>.
- F-Droid source/licence: <https://f-droid.org/en/packages/org.fdroid.fdroid/>.
- EinkBro source/licence: <https://github.com/plateaukao/einkbro>.

F-Droid and EinkBro are GPL-3.0-or-later; the libraries EinkBro includes retain
their own licences. These are upstream licences, not an additional port EULA.

TLS validation is unmodified. Each redirect must pass the fixed HTTPS host/path
allowlist, with no credentials, fragment, plaintext or unbounded redirect chain.
Only GitHub's official release-asset CDN is additionally allowed for EinkBro.
Downloads have byte/deadline/socket limits, length and free-space checks. APK
package identity, minimum Android version and signing-certificate lineage must
match the selected app. Android's installer performs the final cryptographic
APK/signing-lineage verification; the helper never bypasses it.

F-Droid's certificate is pinned from its official
[signing-key documentation](https://f-droid.org/docs/Release_Channels_and_Signing_Keys/):
`43238d512c1e5eb2d6569f4a3afbf5523418b82e0a3ed1552770abb9a9c9ccab`.
EinkBro's certificate is
`85ca929ba5b709f910b7513fd5be1045f0cebf1ad091ab7123ede3380905ba65`,
verified from the official `v16.7.1` ARM64 APK SHA-256
`95f75e7d77004ff63d1dc6d02fbd889a0fb4e5a3ccd5accdb19fb5138feda1fc`,
matching the digest published with its GitHub release; `v16.4.1` and `v16.7.0`
carry the same single signer. A signer change without
a valid pinned lineage requires a reviewed port update, never trust-on-first-use.

Temporary bytes stay in the helper's private cache. A non-exported, read-only
provider grants the system installer access to a random-name verified APK only.
Cancellation/errors clean partial files; installer completion/cancellation
revokes grants and removes staged bytes. Leaving the helper cancels an unfinished
download, while configuration changes retain it. The screen stays awake only
while downloading. A killed process cannot trigger an automatic install: its
partial bytes are cleaned on retry, and abandoned verified cache expires.

## Verification

`deployment/tests/test_app_starters.py` checks the security/integration contracts
and executes the Java URL/alias/storage policy tests. `verify-app-starters.py`
checks source permissions, aliases, offline licence, compiled download/pin
markers and the 512 KB helper size budget. The shared production runtime gate
enforces this on both targets. Android data/APKs downloaded in hardware testing
are never copied back into a payload.

The download, permission, cancellation, cache-cleanup, shortcut-removal and
configuration-change behaviour was exercised on a Paper Pro with the F-Droid
entry and the earlier browser entry; Move-width and 200% text layouts were
simulated on a Paper Pro. The EinkBro entry uses the same code path with a
different pinned source, package and signer: its redirect chain, APK identity
and signing certificate were verified offline against three official releases,
and it has not yet been installed or run on either tablet.

`scripts/build-app-starters.sh /external/apk/releasekey [output]` builds a signed
standalone hot-patch APK using only revision-verified local SDK/JDK/D8 inputs.
The external key must match the selected tablet's production release signer.
