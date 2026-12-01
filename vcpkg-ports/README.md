# vcpkg overlay ports

`vcpkg.json` takes the ports in this directory instead of vcpkg's own
(`vcpkg-configuration.overlay-ports`). An overlay port is used whatever the
baseline says, and needs no entry in `overrides`.

## openssl: the 3.5 LTS line

vcpkg's `openssl` port follows the newest OpenSSL release, which is a short-lived
line (3.6 reached its end of life on 2026-11-01). This one stays on 3.5, the
long-term support line (supported until 2030-04-08). It is vcpkg's own port as it
was for 3.5 (port version 3.5.4), with only the version and the source checksum
changed: the newer port's build scripts use make targets that 3.5 does not have.

MariaDB Shell, its lsp-server submodule and the REST daemon carry the same copy.
The shell bundles the OpenSSL that mariadb-lsp links, and its configure stops
when the two pin different versions, so change all three together.

To move to a new 3.5.x release:

1. Set `version` in `openssl/vcpkg.json`.
2. Set `SHA512` in `openssl/portfile.cmake` to the checksum of
   `https://github.com/openssl/openssl/archive/openssl-<version>.tar.gz`:

   ```
   curl -sL https://github.com/openssl/openssl/archive/openssl-<version>.tar.gz | shasum -a 512
   ```

Drop this port, and pin `openssl` in `overrides` again, once vcpkg's own port is
on an LTS line.
