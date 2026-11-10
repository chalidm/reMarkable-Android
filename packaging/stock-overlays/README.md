# Stock-release overlays

`packaging/rootfs/` is the host payload every supported stock release receives.
A directory here is copied over it only for the stock bases that declare the
matching property in `config/stock/<family>-<release>.env`, so behaviour that
depends on the stock release stays explicit, reviewable and absent from the
releases that do not need it.

| Overlay | Selected by | Purpose |
| --- | --- | --- |
| `cgroup-unified/` | `RM_STOCK_CGROUP_HIERARCHY=unified` | Delegates the container service's cgroup subtree so runc can place and limit the container on the unified cgroup v2 hierarchy, and gives the container, display, ink and power services the CPU weights that replace their nice-based priority there. |

`scripts/build-host-payload.sh` applies the overlay and `scripts/verify-build.sh`
checks that each payload carries exactly the overlays its stock base selects.
Runtime scripts and daemons do not depend on an overlay being present to choose
their code path: they detect the host's cgroup layout themselves.
