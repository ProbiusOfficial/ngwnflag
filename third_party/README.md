# third_party / vendor

`third_party/pcx/` is **not committed** to this repository. It is fetched on demand
by `scripts/prepare-pcx.sh` from:

- Repository: <https://github.com/B1a0k/pcx>
- Pinned commit: `e5f20afe179243d07a6b5d278528eb06e9b7ddb6`

The script applies `patches/0001-add-write-subcommand.patch`, which adds a
generic `pcx write` subcommand built on the same page-cache write backends
(dirtywrap / afalg / dirtyfrag). The resulting `pcx` binary is embedded into
`ngwnflag` at build time so only one static file needs to be uploaded.

The upstream repository does not declare a license in its tree; keep this
fetch-on-build model instead of redistributing its source unless the upstream
author adds an explicit license.
