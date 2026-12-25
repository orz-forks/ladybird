# Crates of webrtc-rs

`[patch.crates-io]` in the root `Cargo.toml` puts these in the place of the crates of the same name and version from
crates.io, for `webrtc` and for the crates that it is made of.

| Directory     | Version | SHA-256 of the archive on crates.io                                |
| ------------- | ------- | ------------------------------------------------------------------ |
| `webrtc-mdns` | 0.17.3  | `a904897c6eb7fd770bec8dc26c4b8c0c21715d6f0e3047e5e6e45816a4fd027f` |
| `webrtc-util` | 0.17.3  | `3b5fefd16348c0923d686d02a8d0c3eed16115190fdb64ee163ee4310bbf57e1` |

They are `mdns/` and `util/` of <https://github.com/webrtc-rs/webrtc> at commit
`a3c3f4dff44f2c935be3535ae94330770cd50dbd`, under the MIT License or the Apache License 2.0. We have the `src/`,
`Cargo.toml`, `README.md` and licenses of the archives, and leave out the benchmarks, examples, images and change logs.

## Taking a new version

The version has to be the one that `Cargo.lock` would name without the patch. Cargo only warns about a patch that
nothing uses, and then builds the crate from crates.io.

1. Replace the files of both crates with those of the new archives, in a commit of its own.
2. Run `cargo metadata --format-version 1`, which updates `Cargo.lock`. There may be no `[[patch.unused]]` in it.
3. Run `Meta/CMake/flatpak/generate-cargo-sources.py`.
4. Update the table above.
