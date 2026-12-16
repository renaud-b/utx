# Safe pull for tracked UTX projects

## Invariant

`utx pull` is distinct from initial `utx download`:

- `download` reconstructs a project in a new directory and refuses existing files.
- `pull` compares the remote manifest and remotely reconstructed files with a
  local tracked checkout. It **must not overwrite local edits**, staging, or
  `.utx/config.json`.

## Preview and application

Run in an initialized UTX project:

```bash
utx pull --dry-run
utx pull
utx pull --api-target 127.0.0.1:8080
```

The preview is read-only. Running without `--dry-run` attempts only
`RESTORE` and `UPDATE` operations; conflicts remain untouched.

The CLI obtains the manifest chain ID from the local project config. A wallet is
not required. It retrieves the remote deploy manifest, validates paths/chain IDs,
then downloads HTML, JavaScript, CSS, Markdown, Go and C++ source bytes from
the node's `/render/{chain_id}`, requiring a matching chain projector and
response Content-Type. JSON, Graph and Identity continue using local decoding
of `/graph/{chain_id}`. Binary Artifacts retain their published-descriptor
verification, with `/render` + size/SHA-256 + manifest MD5 checks. Source
responses are streamed with a 64 MiB cap; unrecognized or missing render
output fails closed.

The output classifies targets as:

| Status | Meaning |
| --- | --- |
| UP-TO-DATE | Local and reconstructed remote bytes are identical. |
| RESTORE | Local destination is absent and can be restored. |
| UPDATE | Local bytes still equal the last locally synchronized MD5; remote bytes differ. |
| CONFLICT | Local edits, staging with differing contents, missing baseline, untracked collision or different chain/kind. |
| REMOTE-REMOVED | Local tracked path no longer exists in the remote manifest. Nothing is deleted. |
| ERROR | Unsafe/inaccessible local path or inability to reconstruct verified remote content. |

The preview deliberately does not resolve semantic graph equivalence: text can
render differently due to parser/generator changes without representing a
different canonical graph. The existing `last_synced_hash` is a *local byte*
baseline, not a consensus state commitment, and may differ from generated
remote bytes.

Staged selections are preserved even when local and remote bytes match. Local
tracked paths absent remotely are reported, never deleted. Untracked local
files not mentioned by the remote manifest are left alone.

### Applying safe changes

`utx pull` first classifies *all* remote entries. Only `RESTORE` and
`UPDATE` candidates are installed. Immediately before each installation,
the CLI reloads staging and rechecks the local bytes. A temporary file in the
destination directory is flushed and installed atomically. New files use
exclusive hard-link creation; existing file updates use same-directory rename
only after comparing the expected bytes and inode metadata. Directory symlinks
are refused. This guards against normal concurrent edits, but like
`safe-download` assumes there is no malicious writer racing the final
metadata check and rename.

On successful installation, the local versioned manifest records the target
and MD5 of the **reconstructed downloaded bytes**. This may differ from the
remote manifest's source-byte MD5 because generators can normalize formatting.
The CLI uses that local baseline to keep `utx status` meaningful. It preserves
other tracked entries, including targets absent in the remote manifest; it does
not blindly replace the local manifest with the network's copy.

The manifest is saved atomically, with a final unchanged-content check, only
when its semantic contents actually changed. `.utx/staging.json` and
`.utx/config.json` are never written. If a target is modified during the
pull, that target is skipped. Independent safe targets may still succeed; the
resulting partial application is reported. If persisting the manifest fails,
updated files can remain and a subsequent pull can reconcile the local
synchronization baseline. A pull never submits transactions.

`--dry-run` performs no local writes and returns nonzero on fetch/validation
errors. An applying pull returns nonzero for unresolved conflicts or write
errors as well. This is a conservative byte-based synchronization model, not
a three-way source merge or a global multi-chain snapshot.
