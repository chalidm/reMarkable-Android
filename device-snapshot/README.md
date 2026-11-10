# Paper Pro read-only snapshot

This directory is the ignored destination for the owner-supplied, read-only
Paper Pro inputs needed by a local build. The reviewed manifest permits only
the proprietary panel library plus stock `os-release` and `proc/version`
identity files. Kernel, device-tree and host artifacts are built from pinned
public source; the offline image composer reads other required system material
from the owner's verified stock-root backup.

Do not place documents, notebooks, account information, Wi-Fi configuration,
SSH private keys, device certificates, tokens, or other personal/secrets data
here. The release/source manifests record provenance and expected checksums,
not the vendor binaries themselves.
