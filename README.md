# Utopixia CLI (`utx`)

`utx` is the command-line deployment tool for Utopixia. It lets you initialize
a project, track and stage files, deploy selected content, and download files
from the network.

## Install

For Linux amd64:

```bash
curl https://raw.githubusercontent.com/renaud-b/utx/refs/heads/main/install.sh | bash
```

## Quick Start

```bash
utx init
utx login <wallet_path>
utx add <file1> [file2 ...]
utx status
utx pull --dry-run  # preview remote changes without writing
utx pull            # apply safe updates and restore missing files
utx deploy "message"
```

`add` selects files for the next deployment; only staged paths are deployed.
After finalization the selection is cleared. You can stage a directory recursively.
The deployment planner runs on the node; there is no local commit/push queue.

## Documentation

For immutable binary content (no staging or project required):

```bash
utx content publish photo.jpg --wallet wallet.json
utx content download artifact-<digest> --output photo.jpg

# Client-side encryption with a random local key or your own secret
utx content publish secret.pdf --wallet wallet.json --encrypt --generate-key
utx content publish secret.pdf --wallet wallet.json --encrypt --key-file ./my.key
utx content publish secret.pdf --wallet wallet.json --encrypt --password
utx content download artifact-<digest> --output secret.pdf --decrypt --key-file ./my.key
```

See [docs/content-artifact-cli.md](./docs/content-artifact-cli.md) for the
content commitment and verification guarantees.

See [utx.md](./utx.md) for the full manual,
[docs/deploy-workflow.md](./docs/deploy-workflow.md) for deployment invariants,
and [docs/safe-pull.md](./docs/safe-pull.md) for tracked-project comparison.
