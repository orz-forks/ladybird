# Crates of webrtc-rs, with a change of ours

`[patch.crates-io]` in the root `Cargo.toml` puts these in the place of the crates of the same name and version from
crates.io, for `webrtc` and for the crates that it is made of.

| Directory     | Version | SHA-256 of the archive on crates.io                                |
| ------------- | ------- | ------------------------------------------------------------------ |
| `webrtc-mdns` | 0.17.3  | `a904897c6eb7fd770bec8dc26c4b8c0c21715d6f0e3047e5e6e45816a4fd027f` |
| `webrtc-util` | 0.17.3  | `3b5fefd16348c0923d686d02a8d0c3eed16115190fdb64ee163ee4310bbf57e1` |

They are `mdns/` and `util/` of <https://github.com/webrtc-rs/webrtc> at commit
`a3c3f4dff44f2c935be3535ae94330770cd50dbd`, under the MIT License or the Apache License 2.0. We have the `src/`,
`Cargo.toml`, `README.md` and licenses of the archives, and leave out the benchmarks, examples, images and change logs.

## What we change

These two crates open every socket of a peer connection, look its names up and list the interfaces. We let the embedder
do that instead, for a process that may not:

- `webrtc-util`: a `Net::Custom` takes the interfaces and the UDP sockets of ICE and TURN from a `SocketProvider`. It
  never looks a name up, so ICE servers have to come with addresses.
- `webrtc-mdns`: `set_socket_provider()` sets who opens the multicast sockets, for the whole process.

Without a provider nothing changes. The tests are in `Libraries/LibWebRTC/Rust/src/socket_provider_tests.rs`. Those that
the crates come with don't run here, as `Cargo.lock` lacks what only they need.

## Taking a new version

The version has to be the one that `Cargo.lock` would name without the patch. Cargo only warns about a patch that
nothing uses, and then builds the crate from crates.io.

1. Replace the files of both crates with those of the new archives, in a commit of its own.
2. Apply our change again. `git log -p` of this directory has it, as the commit after the last one of step 1.
3. Run `cargo metadata --format-version 1`, which updates `Cargo.lock`. There may be no `[[patch.unused]]` in it.
4. Run `Meta/CMake/flatpak/generate-cargo-sources.py`.
5. Update the table above.
