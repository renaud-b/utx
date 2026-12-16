# Safe pull for tracked UTX projects

## Invariant

`utx pull` is distinct from initial `utx download`:

- `download` reconstructs a project in a new directory and refuses existing files.
- `pull` compares the remote manifest and remotely reconstructed files with a
  local tracked checkout. It **must not overwrite local edits**, staging, or
  `.utx/config.json`.

## Preview phase (this PR)

Run in an initialized UTX project:

```bash
utx pull --dry-run
utx pull --dry-run --api-target 127.0.0.1:8080
```

This first phase is intentionally read-only; `utx pull` without `--dry-run`
is rejected until safe updates are implemented.

The CLI obtains the manifest chain ID from the local project config. A wallet is
not required. It retrieves the remote deploy manifest, validates paths/chain IDs,
then fetches the graph state for each structured target and reconstructs source
with the same generators as `download`. Binary Artifacts use the existing
`/render` + size/SHA-256 + manifest MD5 consistency checks.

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

Unmodified tracked files may be safely eligible for updates, but this phase
does not apply them. Staged selections are preserved even when local and remote
bytes match. Local tracked paths absent remotely are reported, never deleted.
Untracked local files not mentioned by the remote manifest are left alone.

No project files, versioned manifests or private configuration are written.
The CLI rejects symlinks in existing local paths, including parent directories;
missing files are distinguished from unreadable/unsafe entries. It reports a
nonzero exit code for fetch/validation errors. Conflicts are reported without
making preview itself fail.

## Next phase

Safe application will re-check each file immediately before any write, preserve
conflicts, install downloads atomically, and update synchronization metadata
without clearing staging or mutating private configuration. A separate PR will
carry that write invariant. No deploy transactions are submitted by pull.
