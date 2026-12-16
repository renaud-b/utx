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

This base command handles raw public bytes. Encryption is a distinct, layered
feature: it must be done entirely on the client before publication and after
a verified download, without giving the network any key material.

No changes to consensus, transaction serialization or content-addressed
projectors are needed.
