# E-ink user interface

The Android product is configured for a slow reflective panel rather than a
phone display. It uses the selected tablet's native geometry, high-contrast opaque UI,
zero framework animation scales and content-driven panel updates.

## Navigation welcome guide

E-Ink Center owns a task-less welcome dialog explaining the actual custom bottom
navigation controls with their navbar drawable resources. It reads SystemUI's
effective navigation configuration rather than assuming every model has five:
Paper Pro shows Refresh, Pen refresh, Fast ink, Screen mode and Margin Notes;
the narrow Paper Pro Move shows only Refresh, Screen mode and Fast ink, in that
order. It adds no activity, launcher icon, Recents entry, network access or
telemetry. The high-contrast
dialog is animation-free, width-limited and scrollable (including at enlarged
font sizes), with compact padding/type on narrow screens and a fixed checkbox /
close footer. Icon rows are explanatory, not alternate action buttons.

The host session broker publishes a read-only guest notice at
`/dev/remarkable/android-session` only after the session is idle in Android, the
physical Home-ready gate has completed and the CPU has settled: one two-second
window with at least half of the CPU time idle, or 90 seconds at most. The
guide is a full-screen software render, and on a Move first boot it used to
appear while Android's start-up work still saturated both cores. Its random generation changes on
each real stock-to-Android transition, including a thawed container, and on a
new host boot. Ordinary screen wakes and broker/app restarts retain the current
generation. A directory observer plus the existing five-second heartbeat cover
events missed while Android was frozen. Missing or malformed host evidence
defers the guide; a timer or `BOOT_COMPLETED` alone cannot open it over startup.

After successful window attachment, `remarkable_navigation_guide_session` in
Android Secure Settings records the generation to prevent repeat popups during
the same session. Closing with **Don't show this again** checked sets the stable
`remarkable_navigation_guide_hidden` key to `1`. Neither key is versioned or
reset by E-Ink Center; the permanent choice survives app updates, app-data
clearing, session changes and reboot for the lifetime of Android userdata. A
failed save leaves the dialog open with an explanation. Sleep, session departure
or service shutdown dismisses the window without committing the checkbox.

Host and guest changes ship together. Test the policy with
`ctest -R 'guest-session-notice|navigation-guide'`; hardware verification should
also cover a first display, unchecked close + stock return, ordinary wake,
process/broker restart, checked close + stock return, and large-font scrolling.

## System presentation

Product overlays provide a white wallpaper and surfaces, black text and icons,
opaque status/navigation bars, larger touch targets and e-ink-safe notification
cards. Blur, translucent scrims, live wallpaper and decorative motion are
disabled. The notification shade opens directly rather than animating from an
intermediate position.

The phone-style navigation window used on Paper Pro Move is itself declared
opaque and always paints paper white. SystemUI pins every stock and custom
navigation icon to full black and ignores app-requested low-profile fades.
Consequently an app that asks Android for a transparent or contrast-scrimmed
bar cannot leave a gray band or partially tinted controls on the panel. Paper
Pro's Launcher3 taskbar follows the same white-surface/black-control contract.

InkLauncher is provisioned as the HOME role before the first launcher activity,
so first boot does not show a launcher chooser. Its first-run order puts the
reMarkable session switch and E-Ink tools first, followed by Sketch, Margin
Notes, the standard system apps, WebView Browser and optional Obtainium.
Unlisted sideloaded apps follow alphabetically, and a user's drag ordering takes
precedence thereafter. A long press starts a normal launcher drag: holding the
icon at either horizontal edge exposes an existing page or creates a new one on
that side of the default Home page. Dropping persists both its page and
position; empty side pages are removed. Horizontal swipes and the PREV/NEXT
controls move between populated pages, while Home always returns to the default
page. Tapping the large clock opens Clock, and tapping the date opens Calendar.
Both targets can be changed independently under **E-Ink Center → Display &
system → Home screen shortcuts**; an unset, removed or disabled custom target
safely falls back to Clock or Calendar. Launcher3 QuickStep
remains installed for Recents and the taskbar; Recents exposes an
always-available **Clear all** action.

During Android startup, a single non-interactive loading frame covers package
provisioning and Home layout. Finger and pen input remain held until the
provisioned InkLauncher frame is exact and quiet on glass. The release uses one
clean colour endpoint, so transient setup frames are neither visible nor
accumulated as pigment and Home does not immediately flash a second time.
The panel owner performs this final clean asynchronously from frame admission.
Android frames keep receiving their normal one-second-deadline acknowledgements
while the waveform runs, and late clock/layout updates queue behind the owned
startup snapshot. Input is released only after a successful physical completion;
a failed clean or a replacement frame client requires a fresh exact scene.
HWC reports the adapter's initial target-only, null-buffer transaction separately
as `clientTarget initialEmpty`: it has no application layers or pixels yet.
Missing targets with application layers, or after rendering has begun, still
count as presentation failures and dropped frames.
On fresh userdata the provisioning receiver runs at the head of the
`BOOT_COMPLETED` queue; base-image maintenance receivers therefore cannot hold
an otherwise ready Home behind the startup frame.

SystemUI's clock/start-side group is forced fully opaque. On Paper Pro this
avoids an offscreen alpha-layer path which can produce a vertically mirrored
clock on the GC600 renderer; Move keeps the same deterministic opaque UI.
Small clock, battery, caret and status changes are allowed as localized
updates in every display mode. Exact changed pixels in application content use
the narrow Pen actuator; system-bar glyph fragments are grouped into a small
padded region and use the vendor's static-UI waveform. This keeps clocks live
without a whole-screen flash and without re-driving coloured app content.
RGB565's small channel-rounding differences are treated as neutral here;
genuinely chromatic system indicators continue to use the colour waveform.

## E-Ink Center

E-Ink Center stores one default profile under **All apps** and optional
per-package profiles. An app without an explicit profile always follows the
current default. Reverting a package removes all of its overrides rather than
copying the current default values.

Paper Pro keeps the wide, side-by-side app index and detail pane. Paper Pro
Move uses a full-width index and opens the selected profile as a second
full-width pane; its global settings are a single scrollable column. These are
separate Android resource configurations, not a runtime scale transform, so
the compact Move layout cannot displace the established Paper Pro layout.

The four selectable modes are:

| Mode | Description |
| --- | --- |
| Monochrome, fast | Fast localized black-and-white updates with more residual pigment. |
| Monochrome, clean | Sharp black-and-white updates; slower, with localized clock/status updates. |
| Color, flicker-reduced | Partial colour updates and a content-driven clean after pigment debt settles. |
| Color, clean | Complete composed-scene comparison, followed by one full colour clean when material content settles. |

`Color, flicker-reduced` is the default. Stored values for display policies
which are not available in this release migrate to that mode.

Each profile can also contain:

- full colour adjustment (brightness, contrast, gamma, saturation, hue,
  temperature, tint and RGB gains);
- idle cleanup, reader page-count cleanup and changed-finger-tap cleanup;
- an update hold after finger interaction;
- large-animation detection with an area threshold;
- Fast Ink width and firmware palm rejection; and
- optional monochrome colour flattening.

The refresh controls expose only behavior used by the selected waveform.
`Color, clean` already cleans each settled material scene, so page/tap counters
are disabled for it. `Monochrome, fast` already uses the animation waveform.
The idle value is not a periodic screen timer: elapsed time alone cannot earn a
refresh. It is the quiet boundary for already accumulated, qualifying content
damage.

Tap cleanup counts completed finger taps, excludes pen and scrolling, and only
cleans once actual screen damage settles. An unchanged screen does not flash
just because the tap counter reached its threshold. Animation detection requires
the configured share of the screen to keep changing; eligible updates temporarily
use the fastest black-and-white waveform and return to the app's selected mode after the scene
settles. The update hold delays presentation after an eligible touch but does
not delay Android input.

## Quick overlay

The taskbar E-Ink button opens a fixed, non-animated sheet immediately above
the navigation bar. Its tabs provide mode, colour and per-app refresh controls.
Selecting a mode applies it to the foreground app and closes the sheet.

The Refresh tab's question-mark button opens a plain-language help popup. It
explains scope, idle cleanup, finger-tap cleanup, detected page turns, animation
detection, update delay, Off, unavailable controls and the two different reset
actions. It is
read-only: opening it does not change the app, its profile or the tab's scroll
position. Back or "Back to settings" returns to the same tab.

The question-mark button sits at the left of a fixed scope row, vertically
centred with All apps / This app. "These settings come from" is end-aligned
directly beside that selector and can wrap on the narrower Move or with
enlarged text; the tab has no separate heading.
The row stays above the controls' scroll area. Help text scrolls separately
between a heading and an always-visible close button, with a width and height
capped to the available display. This accommodates the narrower Move and
enlarged Android text. Both windows are task-less and share one lifetime: app
switch, overlay toggle, sleep and service teardown close the help as well as
the sheet. E-ink cleanup covers their combined screen region when necessary.

E-Ink Center declares the platform-signature `SYSTEM_APPLICATION_OVERLAY`
permission explicitly. Its separate application UID does not rely on the old
system-UID exemption or on a user-granted "draw over other apps" app-op. The
sheet is a trusted system application overlay, so an app cannot hide the
system display controls by suppressing third-party overlays.

The system app is persistent to protect the display controller from ordinary
cached-process eviction. Every process recreation starts its sticky foreground
service; boot and package replacement provide additional recovery entries.
The navbar also restarts an absent service and resolves the foreground app
before showing the picker. Repeated starts do not reset tuning or duplicate
polling. This adds no wake lock, alarm, or battery-optimization exemption: the
existing screen-off and deep-sleep behavior is unchanged. Persistence is not a
guarantee against a kernel-wide OOM or administrative removal.

Before open, close, selection or layout mutation, E-Ink Center publishes the
union of the sheet's old and new screen bands. Displayd waits for a real RGB
change inside that band and for it to settle, then performs one whole-panel
clean. This clears both the arriving and departing overlay without allowing an
unrelated clock update to start, postpone or repeat the cleanup.

With Pen Refresh enabled, a stationary long pen contact opens the same sheet.
The marker is grabbed by the host in that mode, so neither the long contact nor
the short refresh contact interacts with Android UI. Finger touches never
activate either pen gesture.

Paper Pro retains its five E-Ink navigation actions. On the narrower Move,
SystemUI exposes exactly three beside the stock Back, Home and Recents buttons:
manual refresh, E-Ink Center and Fast Ink pen mode.

## Pen and touch features

Per-app Fast Ink renders a temporary low-latency marker path on the host and
reconciles it against the app's next complete frame. It is lease-bound and is
removed on app switch, screen-off, process loss or failed reconciliation.
Sketch (InkPad) uses an explicit watermark variant for its own saved canvas
when it has an isolated application UID and both host-ink permission groups.
An older installation can retain the shared system UID across APK updates;
that identity is deliberately rejected by the host. On those installations,
Sketch's Fast button and the navbar use E-Ink Center's authorized per-app
prediction instead, without migrating or deleting drawings. The temporary
prediction uses the per-app black brush; Sketch still saves its own selected
colour and nib. Its button follows the acknowledged host state rather than
claiming success before the connection exists. A private-UID installation
that holds neither the host-ink groups nor the fallback's `STATUS_BAR` gate
hides the Fast button instead of offering a dead control. The navbar resolves the current
foreground app before toggling, including the first press after an app switch
or service restart.

Sketch keeps its original toolbar on wide windows. Compact windows, including
Move, pin Fast beside horizontally scrollable editing controls and place brush
selectors in a separate scrollable row, with 48 dp touch targets.

Pen Refresh and Fast Ink are mutually exclusive. Enabling Pen Refresh disables
both predictive ink modes; while enabled, a short pen contact performs exactly
one manual full refresh and a stationary long contact opens E-Ink Center.

Optional instant finger feedback draws a brief localized monochrome-fast ring
at the touch position. It applies to fingers only, does not alter the selected
app mode and does not inject or replace input.

The tap-hold-slide gesture can force monochrome-fast updates during a deliberate
scroll. Hold duration and travel threshold are global settings; per-app large
animation detection is a separate content-based mechanism.

## Colour and monochrome conditioning

Colour transforms are applied on the host before panel submission and never
change the app's buffers. Monochrome modes condition the entire accepted scene,
including mode transitions, so stale colour cannot remain visible. Plain white
and near-neutral endpoints are normalized for the Gallery 3 panel to reduce
speckled colour residue.

Displayd keeps one canonical frame independent of incoming RGB565/XRGB/RGBA
byte order. Format changes are normalized rather than resetting the differ and
redriving an unchanged panel. Manual refresh, wake, mode transition and clean
endpoints request an exact complete scene when required.

## Device settings

The E-Ink Center settings screen contains only global device behavior:

- instant finger feedback;
- tap-hold-slide gesture thresholds;
- a **Keep Wi-Fi awake during sleep** toggle, off by default;
- background user-app budget (`None`, 1, 2 or 3);
- frontlight control; and
- standby-image selection.

The background budget retains Recents cards but force-stops excess background
packages and applies Android's background restriction. Returning to an app
removes its restriction before launch. This controls user applications only;
SystemUI, the launcher and required platform services are excluded.

With **Keep Wi-Fi awake during sleep** off, the host records whether Android
Wi-Fi was enabled, disables it at the accepted screen-off edge, and restores it
only on an attended wake. A radio that was already off remains off. Enabling
the option leaves Wi-Fi untouched in standby. The setting and state-safe
restoration behavior are identical on Paper Pro and Paper Pro Move.

A custom standby image is stored in encrypted host storage and shown as a
thumbnail. Clearing it restores the default transparent standby marker over
the last page actually submitted to the panel. See `ANDROID_SLEEP.md` for the
panel-settle and wake ordering.

## Developer tools

E-Ink Metrics reads bounded, privacy-safe host counters and can show a compact
HUD. Margin Notes provides a sparse per-app ink layer whose capture uses
displayd's canonical frame rather than Android's screenshot path.
Its Edit action hosts the shared Sketch editor inside Margin Notes, so the
editor reads and saves the original private notebook under the correct app
identity. It does not open another app's private directory or grant broad
storage access. Back returns to the notebook gallery.

These tools use the same brokers and policy implementation as normal apps;
they do not open panel devices or bypass the host ownership boundary.
See [Android host authentication](ANDROID_AUTH.md) for the app identity and
permission contract, including older-installation compatibility.
