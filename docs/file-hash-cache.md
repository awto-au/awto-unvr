# File hash cache (#378, #390)

Lazy SHA-256 of every file on woomera's data filesystems, stored in the file's own `user.*` xattrs. Lets a client ask "is this the same file?" without rereading it.

- Script: `scripts/file-hash-cache.py`; box copy `/usr/local/bin/file-hash-cache.py`.
- Filesystems: `/srv/mirror`, `/srv/single`.
- Auxiliary and lazy: it must never slow a transfer. Hashing waits for idle disks and an overnight window.
- Scope: xattr schema + CLI + heartbeat + bitrot re-verify + rehash request spool. **No network API** (see Not built).

## How it works
- systemd timer per filesystem: `awto-filehash@mirror`, `awto-filehash@single` (unit files written by `install`).
- Each pass, in order:
  1. Serve the request spool (below).
  2. Outside the run window: write heartbeat note `outside run window`, exit.
  3. Walk the tree from the resume cursor, in a fixed order (per dir: files sorted, then subdirs sorted); per regular file:
     - hash present and mtime+size match → fresh, one stat; if re-verify is due, re-read it right there.
     - hash missing or mtime/size differ → stale; hash it, write xattrs.
     - modified < 600 s ago → "settling", skipped until the next lap (still being written).
     - changed while being hashed → "settling", retried next lap.
- Skipped dirs: `#recycle`, `.tools`, `.snapshots`. Symlinks and non-regular files ignored.

### Laps and the resume cursor
- A lap = one walk of the whole tree, spread over as many passes as it takes.
- Pass stops at the budget, including mid-walk; it never stats past the deadline. Root-relative path of the last finished file → `/var/lib/awto-filehash/<name>.cursor.json` (`cursor`, `lap_started`, `stuck`).
- Next pass resumes after the cursor. Dirs that sort entirely before it are not listed or stat'd.
- Walk reaches the end → lap complete, cursor cleared; next pass starts a new lap.
- Cursor file for a different root is ignored (new lap).
- A file cut off by the budget mid-read (not while paused before its first byte) is retried from the start of the next pass; cut off again (a full pass was not enough) → skipped until the next lap, counted in `skipped_long`, logged. Stops one huge file pinning the lap.
- Why: a whole-tree walk past the deadline (stat + xattr per file just to count) on a cold HDD cache outran `TimeoutStartSec`; the pass was killed before writing the heartbeat or serving requests (#390, 2026-12-02).

## Staying out of the way
- Unit: `Nice=19`, `IOSchedulingClass=idle`, `IOWeight=1`, `CPUWeight=1` (bfq honours the cgroup weight).
- Pressure back-off: every 100 files walked, before each file read and every 32 MiB read, `/proc/pressure/io` `some avg10` is checked; above 10 % the scan pauses, polling every 2 s, until it drops.
  - Pauses are bounded by the pass budget: budget gone while paused → pass ends, work resumes next pass.
  - The same check ends a read in progress once the budget is gone: overrun past the deadline ≤ 32 MiB read + one stat.
  - The scan's own stalls count in `some`, so a lone scan runs at a low duty cycle; deliberate.
  - Heartbeat records `pauses` and `paused_s`.
- Run window `--window HH:MM-HH:MM` local time (default `off`: hash any time, the I/O-pressure back-off yields to other work; Dan 2026-12-02).
  - Spool requests are served outside the window.

| Setting | Value | Why |
|---|---|---|
| Budget per pass | 600 s | bounded pass; resumable |
| Gap between passes | 5 min after a pass ends | `OnUnitInactiveSec` |
| `TimeoutStartSec` | 720 s | 1.2 × budget; overrun bounded by one 32 MiB gate step |
| Settle window | 600 s | files being copied in are not read back while written |
| Pressure threshold | 10 % `some avg10` | ≥ 1 s of every 10 s stalled = other users on the disks |
| Pressure gate | 32 MiB read / 100 files walked | check often enough to yield, rarely enough to cost nothing |
| Pause poll | 2 s | kernel refreshes PSI averages every 2 s |
| Re-verify age | 90 days (`--reverify-days`) | each file re-read about once a quarter |
| Stall threshold | 2 × (budget + gap) = 30 min | heartbeat older than this = not running |

## xattr schema (the data API)
| Attribute | Value | Meaning |
|---|---|---|
| `user.sha256` | 64 hex chars | SHA-256 of the file content |
| `user.sha256.mtime_ns` | integer | mtime when hashed |
| `user.sha256.size` | integer | size when hashed |
| `user.sha256.at` | epoch seconds | when the hash was first computed for these stamps |
| `user.sha256.verified_at` | epoch seconds | last time a read of the content matched the stored hash; absent on older files, read as `at` |
| `user.sha256.suspect` | 64 hex chars | present only after a mismatch at unchanged stamps: the hash the re-read produced |

- Writing is the script's job only; xattr writes change ctime, not mtime, and do not affect dedupe.
- Rewriting a hash (stamps changed) sets `at` and `verified_at` to now and removes `suspect`.

### Currency rule for external clients
Read the xattrs and `stat` the file, then:

| State | Condition |
|---|---|
| unhashed | `user.sha256`, `.mtime_ns`, `.size` or `.at` missing or not parseable |
| stale | `mtime_ns` ≠ current mtime in ns, or `size` ≠ current size |
| suspect | not stale, and `user.sha256.suspect` exists |
| fresh | not stale, no `suspect` |

- Evaluate in this order: unhashed, stale, suspect, fresh.
- Fresh = the hash described the file at these stamps. `now − verified_at` (or `at` if absent) says when the content was last proven; same-stamp rot is only caught by a re-verify.
- Suspect = do not trust the file or the hash; stored hash is kept as the evidence. `file-hash status` on the box lists it.
- Only NFSv4.2 clients can read `user.*`; SMB cannot. Mtime must be compared in nanoseconds (NFSv4 reports them).
- A client wanting a current answer for stale or unhashed requests a rehash (below).

## CLI
```
./dev.py file-hash install                  # copy script to the box, enable both timers
./dev.py file-hash uninstall                # disable timers, remove units and box copy
./dev.py file-hash status                   # heartbeat summary per filesystem; exit 1 if any suspect
./dev.py file-hash get PATH                 # one file; PATH is a path on the box
./dev.py file-hash request PATH [--wait S]  # queue a rehash, optionally wait for the result
```
- `get` prints JSON, exit code: 0 fresh, 1 unhashed, 2 stale, 3 suspect.

```json
{"path": "/srv/mirror/a.flac", "sha256": "ab12…", "state": "fresh", "hash_age_s": 5120, "verified_at": 1763400000, "verified_age_s": 5120, "mtime_ns": 1763400000000000000}
```
- `state` is `fresh`, `stale`, `unhashed` or `suspect`; `sha256` is `null` when unhashed; `suspect` adds `suspect_sha256`.

## Bitrot re-verify
- Due: fresh, not suspect, `verified_at` older than `--reverify-days`. Re-read inline when the walk meets it, under the same throttle and budget; each file is due-checked once per lap.
- Re-read matches → `verified_at` = now (`at` unchanged).
- Re-read differs, mtime and size unchanged → suspect:
  - stored hash is not overwritten; `user.sha256.suspect` set; entry recorded in `/var/lib/awto-filehash/<name>.suspects.json`; logged.
  - Heartbeat `suspect_count` > 0 and `suspects` (first 50); `status` prints them and exits 1.
  - Suspects are not re-read each pass. An entry is dropped when the file is gone, its stamps change (rehash then applies), or a later read matches again.
- File changed during the re-read → "settling", no change to xattrs.

## Rehash request
- `file-hash-cache.py request PATH [--wait S]` (box side, root): path must be absolute, no `..`, resolve (symlinks followed) to a regular file under `/srv/mirror` or `/srv/single`. Else error JSON, exit 5.
- Writes `/var/lib/awto-filehash/requests/<id>.json` and starts `awto-filehash@<fs>.service` (`--no-block`; no-op if running).
- A pass serves its filesystem's requests at start, every 100 walked files and every 2 s while paused for pressure, so a running pass answers within seconds. Not subject to the run window, pressure back-off or settle window.
  - Subject to the pass deadline: one cut off mid-read gets `state: error` (file too big for one pass); requests not yet started stay queued.
  - Serving = read the file; unhashed or stale → hash and write xattrs; fresh → re-verify (match updates `verified_at`; mismatch = suspect).
- Result: `/var/lib/awto-filehash/results/<id>.json` (the `get` record plus `id`, `outcome` = hashed | verified | suspect | settling, or `state: error`); results unread after 24 h are deleted.
- Without `--wait`: prints `{"id", "state": "queued"}`, exit 0. With `--wait S`: polls every 1 s up to `min(S, 1020)`; prints the result and exits like `get`; on timeout prints `state: pending`, exit 4.
  - 1020 s = worst case for a request: a pass just started (720 s) + 5 min gap.

## Heartbeat (lag and stopped-daemon detection)
- File `/var/lib/awto-filehash/<name>.json`, rewritten atomically at the end of every pass.

| Field | Meaning |
|---|---|
| `started`, `finished` | epoch seconds of the pass |
| `complete` | `true` = this pass finished the lap |
| `cursor` | root-relative path the next pass resumes after; `null` = next pass starts a lap |
| `lap_started` | epoch seconds the current lap began |
| `walked` | files reached by the walk this pass |
| `hashed`, `fresh`, `settling`, `errors` | files per outcome this pass |
| `skipped_long` | files deferred to the next lap after two budget cut-offs |
| `reverified` | re-verified this pass |
| `suspect_count`, `suspects` | files with unexplained content change; list capped at 50 |
| `pauses`, `paused_s` | pressure back-off episodes and total seconds paused |
| `requests` | spool requests served this pass |
| `window`, `note` | run window; `outside run window` when the pass did nothing |
| `interval_s` | expected pass-to-pass time, used for the stall check |

- `status` output: `mirror: last pass ended 212s ago (resumes after music/a/b.flac, lap started 5400s ago): walked 1830, hashed 41, fresh 1789, settling 0, errors 0; reverified 0, paused 3x/48s, requests 0`.
- Lap progress = `cursor` and `lap_started`; a backlog count is not available (it would need the walk past the deadline).
- Prefix `STALLED` = no pass ended in 2 × `interval_s` (service stopped, failed or starved).
- `no heartbeat: never ran` = timer not installed or first pass unfinished.
- Outside the window the heartbeat keeps the last real pass's counters and updates `finished`, `note`.

## Not built
- Network API (HTTP) for clients that cannot read xattrs: not built. Decision (Dan 2026-12-02, #390): off-box access is NFS (read `user.sha256*` xattrs) + ssh (`get` / `request`).
- Reverse lookup (`sha256` → paths). Needs an index; the xattrs only answer path → hash.
- fs-verity for sealed archives: needs `CONFIG_FS_VERITY` (not enabled) and a test against bees.

## Alternatives checked
- shatag/cshatag: same xattr idea; not packaged for Fedora, maintenance unverified.
- hashdeep/rhash: write hash files, not xattrs.
- git-annex, restic, Kopia: content-addressed stores that own the layout.
- Btrfs checksums: per block, integrity only.
