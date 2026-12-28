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
- Text messages on channels, and direct messages to and from nodes. Direct messages request an acknowledgement.
  Every packet to this node that asks for one is acknowledged, and again when its sender repeats it. A direct message without an acknowledgement is sent up to 2 more times, unless another
  node was heard sending it on. An acknowledgement that arrives after the message failed still marks it as delivered.
- Public key (PKI) encryption of direct messages: X25519 with the SHA-256 of the shared secret as an AES-256-CCM key,
  with an 8-byte tag and a 4-byte extra nonce, like Meshtastic 2.5 and newer. The node's key pair is created once and stored in the
  backend's data directory. Direct messages are only sent this way. Without the public key of the recipient, this node
  asks for it, and the message waits up to 2 minutes before it fails. A received direct message that is encrypted with the
  key of a channel is ignored, as everyone with that key can send it in the name of another node.
- NodeInfo: sent at start and every 3 hours with the node's public key, received NodeInfo provides node names and public keys.

- Rebroadcasting (like the CLIENT role): a packet of another node is sent on once with one hop less, also when this node
  can't decrypt it. Packets to this node, without hops left, or with another node as next hop aren't sent on. The delay
  grows with the SNR, so the nodes that are farthest away go first, and the rebroadcast is dropped when another node
  sends the packet on first.
- Telemetry: a request asks a node for its position and its device metrics. Positions, device metrics (battery) and
  environment metrics (temperature, humidity, pressure) are kept when they answer a request, or come from a saved
  contact. Requests are sent with the node's public key when it is known. Requests of contacts are answered with the
  position and the battery, as far as the user allows that contact, but only when the request was encrypted with this
  node's public key, which authenticates the contact. The answer is encrypted with the contact's public key.

The node number is random and stored in the backend's data directory. The names that nodes announced are stored too, for
the 50 most recently heard nodes.
