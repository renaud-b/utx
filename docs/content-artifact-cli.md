# Content Artifacts in utx

## Invariant
A Content Artifact is identified by its immutable bytes, not a local filename
or a publisher. `utx` never signs a content-artifact deploy plan unless it has
validated the derived chain ID, immutable genesis leaf list and Merkle root,
every planned chunk (including resume suffix), and the deterministic plan hash.

## CLI (standalone, outside an initialized repository if needed)

```sh
utx content publish photo.jpg --wallet ~/.config/utx/wallet.json
utx content download artifact-<64 lowercase hex characters> --output photo.jpg
```

The node endpoint defaults to `127.0.0.1:8080`. Use `--api-target host:port`
to override. Inside a tracked repository, the CLI reuses `.utx/config.json`
to locate the endpoint and wallet. Publishing requires a signing wallet;
downloading does not.

Publishing uses `kind=content-artifact`, `content_b64`, and the ordinary
prepare/sign/submit/finalization flow. No local manifest is staged or changed.
The local CLI independently derives `artifact-` + SHA256(domain || size ||
Merkle root), with 24 KiB SHA-256 leaves and RFC 9162 branch structure. The
content size limit is 8 MiB. Genesis is verified from canonical
Base64(MessagePack(ChainConfig)); the node's planned raw chunks are checked
against the exact file before signature. An already-published content address
produces a verified no-op plan; an incomplete one can be resumed.

The download route `GET /render/artifact-...` supplies exact immutable bytes.
The CLI recomputes the full content commitment and checks it against the
requested ID before creating a new output file. The output is mode 0600,
written through an exclusively created, fsynced temporary file and installed
without replacing an existing file or following parent directory symlinks.
Publication/finalization does not promise historical availability or retention.
A verified hash proves returned-byte integrity, not consensus finality.

## Optional client-side encryption

Publish encrypted bytes as the immutable Content Artifact; the node never sees
the plaintext or decryption key. The chain address commits to the **encrypted**
bytes, so encrypting identical plaintext twice produces different addresses
(random salt/nonce), without a filename in the identity.

### Commands

```sh
# Generate a random 256-bit key, stored mode 0600 in ~/.config/utx/keys/<CID>.key
utx content publish secret.pdf --wallet wallet.json --encrypt --generate-key

# Choose an exact destination for the generated key (must not exist)
utx content publish secret.pdf --wallet wallet.json --encrypt --generate-key --key-out ./secret.key

# Supply an existing 256-bit key in 64-character hexadecimal form
openssl rand -hex 32 > ./secret.key
chmod 600 ./secret.key
utx content publish secret.pdf --wallet wallet.json --encrypt --key-file ./secret.key

# Or use an interactively entered passphrase (prompt + confirmation)
utx content publish secret.pdf --wallet wallet.json --encrypt --password

# Recover encrypted content with the corresponding key mode
utx content download artifact-<digest> --output secret.pdf --decrypt --key-file ./secret.key
utx content download artifact-<digest> --output secret.pdf --decrypt --password

# Without --decrypt, the downloaded file is the raw UTXENC envelope.
utx content download artifact-<digest> --output secret.enc
```

Passwords are requested from /dev/tty with terminal echo disabled; a prompt
cannot be scripted through command-line arguments, stdin or environment
variables. Publishing with a password requires a passphrase of at least 12
characters (length alone cannot guarantee entropy). On a different machine,
only the Content Artifact ID and the correct key or passphrase are required
for decryption; the publishing wallet is not needed. Store or back up keys
**before** relying on the remote content: losing the key permanently loses
access to the plaintext.

### Authenticated envelope: UTXENC v1

The exact binary layout is:

```
"UTXENC" (6 ASCII bytes) | version (1 byte: 0x01) | mode (1 byte)
opslimit (uint32 big-endian) | memlimit_bytes (uint32 big-endian)
salt (16 bytes) | nonce (24 bytes)
XChaCha20-Poly1305 ciphertext followed by its 16-byte tag
```

- Mode 1: a uniformly generated or provided 32-byte key. KDF limits and
  salt are all zero.
- Mode 2: Argon2id 1.3, `OPSLIMIT_MODERATE` and `MEMLIMIT_MODERATE`
  (three passes / 256 MiB in libsodium), with fresh random 16-byte salt.
  Those exact limits are required by the v1 decoder, preventing hostile
  envelopes from requesting arbitrary memory or CPU work.
- Both modes use a new random 24-byte nonce for every encryption, and the
  complete 56-byte header is AEAD associated data. A corrupt header, tag,
  ciphertext or wrong secret prevents plaintext output.
- Envelope overhead is 72 bytes. The entire sealed blob must fit within
  the Content Artifact V1 8 MiB limit, leaving at most 8 MiB - 72 bytes
  of source plaintext.
- Decryption validates the full downloaded content ID *before* attempting
  AEAD, and writes the plaintext only after successful authentication.
- Generated keys are stored in mode 0600, with a private default directory.
  Existing key files must not be readable by group or others. Symlinks and
  destination collisions are refused.
- Neither passphrases nor decryption keys are stored on-chain, in the local
  project manifest, in shell history or in CLI output.

The schema is a local encrypted-container format, not a consensus serialization
change. The Content Artifact and node still see arbitrary immutable bytes.
There is no automatic secret sharing, identity-bound key wrapping, retention
or revocation in this V1.

### Trust boundaries

A correct Content Artifact commitment proves that the downloaded bytes match
the requested hash-derived ID. XChaCha20-Poly1305 authenticates the ciphertext
with respect to its local key. These checks do **not** prove publication
finality, retention, private ownership, or a chain-wide quorum.


No changes to consensus, transaction serialization or content-addressed
projectors are needed.
