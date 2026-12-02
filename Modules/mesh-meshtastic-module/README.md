# Meshtastic backend

[Meshtastic](https://meshtastic.org) protocol backend for the mesh service (`mesh-module`). It registers itself with
`mesh_backend_register()` as `meshtastic`. It has a GPL-3.0 license, and none of its headers are part of the app SDK.

The protobufs come from the official definitions (`Libraries/meshtastic-protobufs`, a git submodule). `generated/` holds their
nanopb code (`nanopb-module`), which `generate-protobufs.py` regenerates after either submodule moved
(requires `pip install protobuf grpcio-tools`).

Supported:

- The LongFast, LongModerate, LongSlow, MediumFast, MediumSlow, ShortFast, ShortSlow and ShortTurbo modem presets (sync word 0x2B), in the frequency slot that the primary channel's
  name selects within the region's band, like Meshtastic does.
- Channels: the primary channel is preconfigured as "LongFast" with the default key. More channels can be added with
  `mesh_set_channel()`, with a 1-byte PSK index, or a 16 or 32-byte key.
- Text messages on channels, and direct messages to and from nodes. Direct messages request an acknowledgement and
  received ones are acknowledged.
- Public key (PKI) encryption of direct messages: X25519 with the SHA-256 of the shared secret as an AES-256-CCM key,
  with an 8-byte tag and a 4-byte extra nonce, like Meshtastic 2.5 and newer. The node's key pair is created once and stored in the
  backend's data directory. A direct message is encrypted this way when the recipient announced a public key. Otherwise it
  is encrypted with the primary channel's key.
- NodeInfo: sent at start and every 3 hours with the node's public key, received NodeInfo provides node names and public keys.

The node number is random and stored in the backend's data directory. The node doesn't rebroadcast packets for
others (like the CLIENT_MUTE role).

Not implemented: positions and telemetry.
