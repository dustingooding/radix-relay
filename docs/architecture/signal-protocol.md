# Signal Protocol Integration

## Overview

Radix Relay uses Signal Protocol's X3DH (Extended Triple Diffie-Hellman) key agreement and Double Ratchet algorithm to provide end-to-end encrypted messaging with forward secrecy and future secrecy.

## Key Management

### Key Types

Peers use two keys to open a session with your node:

1. **Signed Pre-Key**: Medium-term key rotated periodically for forward secrecy
2. **Kyber Pre-Key**: Post-quantum key providing quantum resistance, rotated periodically

### Pre-Key Bundles

A pre-key bundle is a package of public keys that allows peers to establish encrypted sessions without real-time interaction. Each bundle contains:

- Identity key (permanent)
- Signed pre-key (rotated ~7 days)
- Kyber pre-key (rotated ~7 days)

Everyone who wants to write to your node reads the same published bundle, so it has no one-time pre-key: only the first peer could use it, and messages from the others could not be decrypted.

Bundles are published to Nostr relays as kind 30078 events with the tag `d:radix_prekey_bundle_v1`.

## Key Maintenance and Republishing

Your node performs key maintenance each time it connects to a relay, and once a day while it stays connected:

1. Replaces the signed pre-key and the Kyber pre-key if they are more than 7 days old
2. Deletes pre-keys that were replaced more than 7 days ago
3. Publishes a new bundle if any key was replaced

Nothing is rotated while the node is disconnected, because it could not publish the new bundle.

A new peer opening a session does not change the bundle.

## Key Rotation and Forward Secrecy

### Why Keys Rotate

**Forward Secrecy**: If a long-term key is compromised, past messages remain secure because they were encrypted with ephemeral keys that have been deleted.

**Future Secrecy**: The Double Ratchet algorithm ensures that if a session key is compromised, future messages become secure again after the next DH ratchet step.

### Rotation Periods

- **In use**: Each signed pre-key and Kyber pre-key is published for about 7 days
- **Grace period**: A replaced key is kept for 7 more days, so that messages from peers who used the old bundle can still be read

A message that opens a session with a key that has since been deleted cannot be decrypted, and the sender is not told.

### Messages Before the First Reply

Messages that a peer sends before receiving a first reply are protected only by the signed and Kyber pre-keys, which exist for about 14 days. Someone who steals a node's keys in that time can read recorded copies of those messages. Later messages have the full forward secrecy of the Double Ratchet.

## Security Properties

### X3DH Key Agreement

Provides:

- **Forward secrecy**: Once the pre-keys that opened a session are deleted, stolen keys do not reveal it
- **Cryptographic deniability**: Participants can deny message authorship (within the encrypted channel)
- **Asynchronous**: Peers can establish sessions without both being online simultaneously

### Double Ratchet

Provides:

- **Per-message forward secrecy**: Each message uses a unique key
- **Future secrecy**: Self-healing after key compromise
- **Out-of-order message handling**: Messages can be received in any order

### Post-Quantum Security

Kyber pre-keys provide quantum resistance through a post-quantum key encapsulation mechanism (KEM), protecting against future quantum computer attacks.

## Integration with Nostr

### Bundle Publication

Pre-key bundles are published as Nostr kind 30078 events (Parameterized Replaceable Events) with:

- Tag `d:radix_prekey_bundle_v1` for identification
- Tag `v:<version>` for version tracking
- Base64-encoded bundle in the event content

The "parameterized replaceable" property ensures each node has exactly one current bundle on the relay.

### Encrypted Messages

Encrypted messages are published as Nostr kind 1059 events (gift wraps), which hide the sender from relays:

- The event is signed by a throwaway key that is used once
- The recipient's public key is in the event tags, so that relays can deliver it
- The public timestamp is moved up to 2 days into the past
- The sender's identity, the real send time, and the Signal Protocol payload are encrypted

The throwaway-key envelope only hides who sent a message. The Signal Protocol session inside it protects the contents. The envelope is not forward secret: someone who obtains a recipient's Nostr key can learn who sent them recorded messages, but cannot read them.

Relays can still see the recipient, the approximate size of each message, when an event reaches them, and the IP address of whoever publishes it.

### Discovery

Nodes discover peer bundles by subscribing to kind 30078 events with tag `d:radix_prekey_bundle_v1`. When a new bundle is received, it's stored for future session establishment.

## Expected Behavior

### On Connection

When your node connects to a relay:

1. Performs key maintenance
2. Publishes bundle if keys rotated (approximately every 7 days)
3. Subscribes to peer identity announcements (kind 30078)
4. Subscribes to incoming encrypted messages (kind 1059), starting 2 days before the last completed sync

### On Message Reception

When your node receives an encrypted message:

1. Decrypts the message using the Double Ratchet
2. Delivers decrypted message to the user

### On Session Establishment

When your node establishes a session with a peer:

1. Retrieves the peer's most recent bundle from discovered bundles
2. Performs X3DH key agreement using the bundle
3. Initializes a Double Ratchet session
4. Can now send and receive encrypted messages with that peer

## Performance

Bundle republishing is designed to be lightweight:

- Key generation completes in milliseconds
- Bundle serialization is fast (<5ms)
- Network overhead is minimal (~2KB per bundle)

The system is optimized for:

- Low CPU usage during normal operation
- Minimal memory footprint
- Efficient database operations
- Negligible impact on message latency
