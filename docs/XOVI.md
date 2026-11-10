# XOVI in broker-owned stock sessions

A minimal XOVI runtime supplies the **Android** item at the bottom of
Xochitl's main menu while the Android host temporarily runs Xochitl on the
same slot. This direct return entry is mandatory and does not depend on
AppLoad, Vellum or reManager. It does not enable XOVI on a normal stock-slot
boot and never changes the persistent A/B selector.

## Default state

Autonomous XOVI/AppLoad startup is disabled before Android selection. When the
reviewed installation is present, stock preparation enables XOVI's persistent
kill switch and masks known launcher units for the current stock session. This
prevents an extension process from restarting Xochitl outside the ownership
state machine.

E-Ink Center's extensions preference controls additional owner-installed XOVI
extensions. Off is the default. It does not remove the safety-critical Android
return item.

## Broker-owned injection

For every broker-owned Xochitl session, sessiond:

1. verifies the pinned packaged XOVI core, Qt resource rebuilder, QMLDiff patch
   and fixed-function session bridge;
2. creates a runtime-only environment drop-in under `/run`;
3. starts Xochitl through the normal session ownership sequence;
4. verifies the process environment, mapped libraries and a bridge marker
   written only when the injected menu item is instantiated; and
5. removes the runtime environment and any exact broker-owned links when the
   session ends.

When compatible owner extensions are enabled, sessiond adds exact reversible
links for the menu patch and bridge to that service tree. If the owner tree
cannot load cleanly, it retries with the packaged minimal tree. If the minimal
tree or menu verification fails, the stock transition fails closed and the
session state machine returns to Android; it never leaves a stock session with
no visible return control and never unmasks autonomous launchers.

The insertion format follows the public QMLDiff mechanism used by Vellum
packages: an original project `.qmd` adds a final `IconButton` after Settings.
No Vellum or reManager source is copied. The packaged dependencies are pinned
GPL version 3 components with their licence texts and corresponding source:
XOVI v0.3.3, `qt-resource-rebuilder` v19 and QMLDiff at the revision recorded
in `manifests/stock-menu-sources.tsv`.

## Optional AppLoad shortcut

The small switch application is built from source in
`xovi/appload-apps/switch-to-android/`. It writes one atomic `android` request
to the volatile session directory. Sessiond performs all panel, radio,
container and rollback work. The shortcut contains no boot-slot or root-write
operation.

When an owner has AppLoad installed, the app is visible only inside a
broker-owned stock session and is removed before Android ownership returns.
The direct main-menu item remains the normal return path and invokes the same
state-gated request publisher.

## Ownership boundary

XOVI, Xochitl and Android can never own the panel simultaneously. The same
session state machine grants and revokes panel/input/Wi-Fi/USB access whether
owner extensions are enabled or not. Sleep is inhibited for the complete
transition. The project redistributes only the pinned open-source XOVI pieces
needed for its menu; it does not redistribute the proprietary stock
application.
