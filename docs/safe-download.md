# Safe project download

Invariant: a remote manifest cannot choose paths outside the destination or
replace existing files. Validate every path before writing; use descriptor-relative
exclusive creation without following symlinks. Internal CLI and Git paths are
reserved. Download into a fresh directory; existing target/manifest/config files
are refused rather than overwritten. Existing non-symlink directories are allowed.

Artifact downloads use the node's published descriptor and raw /render bytes.
The CLI checks size, SHA-256 and the manifest's existing MD5 synchronization hash.
This is consistency with node-reported state, not independent consensus verification.
Structured source languages (HTML, JavaScript, CSS, Markdown, Go, C++) are
downloaded directly from the node's `/render/{chain_id}` endpoint. Before
accepting the body, the CLI checks the chain's first render-capable projector,
HTTP status and Content-Type, and enforces a 64 MiB streamed byte limit. A
mismatched projector or an HTML error page is never written as source code.

JSON, Graph and Identity retain the existing `/graph/{chain_id}` decoding
because the generic `/render` fallback is *not* equivalent to reconstructing a
JSON document. The CLI no longer compiles local language generators.

After restoring each file, the local manifest records the MD5 of the bytes
actually written, not the upstream source-byte hash. This prevents a fresh
download from appearing as locally MODIFIED when rendering normalized source.
Only binary Artifacts still require their source MD5 to match the remote
manifest as an integrity consistency check.

Dry runs do not write. If a target fails, other already-restored files may remain;
no project metadata is created until all targets succeed. There is no transactional
whole-directory install; retry in a clean directory. The local destination is
assumed not to be concurrently renamed by a hostile local process. Linux/POSIX
exclusive open protects against links and overwrites, not arbitrary local attackers.
No downloaded code is executed.
