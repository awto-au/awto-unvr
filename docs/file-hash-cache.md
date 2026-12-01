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
  3. Walk the tree in sorted order; per regular file:
     - hash present and mtime+size match → fresh, one stat, collected as a re-verify candidate if due.
     - hash missing or mtime/size differ → stale; hash it, write xattrs.
     - modified < 600 s ago → "settling", skipped (still being written).
     - changed while being hashed → "settling", retried next pass.
  4. After the walk (backlog empty, budget left): re-verify candidates, oldest `verified_at` first.
- Skipped dirs: `#recycle`, `.tools`, `.snapshots`. Symlinks and non-regular files ignored.
- Pass stops at the time budget; the next pass resumes (fresh files cost a stat).

## Staying out of the way
- Unit: `Nice=19`, `IOSchedulingClass=idle`, `IOWeight=1`, `CPUWeight=1` (bfq honours the cgroup weight).
- Pressure back-off: before each file and every 32 MiB read, `/proc/pressure/io` `some avg10` is checked; above 10 % the scan pauses, polling every 2 s, until it drops.
  - Pauses are bounded by the pass budget: budget gone while paused → pass ends, work resumes next pass.
  - The scan's own stalls count in `some`, so a lone scan runs at a low duty cycle; deliberate.
  - Heartbeat records `pauses` and `paused_s`.
- Run window `--window HH:MM-HH:MM` local time (default `22:00-07:00`; `off` disables).
  - Assumption: Dan said "ten to seven", read as 22:00-07:00. Confirm.
  - Spool requests are served outside the window.

| Setting | Value | Why |
|---|---|---|
| Budget per pass | 600 s | bounded pass; resumable |
| Gap between passes | 5 min after a pass ends | `OnUnitInactiveSec` |
| `TimeoutStartSec` | 720 s | 1.2 × budget; last file may overrun it |
| Settle window | 600 s | files being copied in are not read back while written |
| Pressure threshold | 10 % `some avg10` | ≥ 1 s of every 10 s stalled = other users on the disks |
| Pressure gate | 32 MiB | check often enough to yield, rarely enough to cost nothing |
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
- Candidates: fresh files with `verified_at` older than `--reverify-days`; processed oldest first within the same budget, after the backlog.
- Re-read matches → `verified_at` = now (`at` unchanged).
- Re-read differs, mtime and size unchanged → suspect:
  - stored hash is not overwritten; `user.sha256.suspect` set; entry recorded in `/var/lib/awto-filehash/<name>.suspects.json`; logged.
  - Heartbeat `suspect_count` > 0 and `suspects` (first 50); `status` prints them and exits 1.
  - Suspects are not re-read each pass. An entry is dropped when the file is gone, its stamps change (rehash then applies), or a later read matches again.
- File changed during the re-read → "settling", no change to xattrs.
- Candidate list is capped at 50000 (oldest kept); `reverify_due` counts all due files not yet re-read.

## Rehash request
- `file-hash-cache.py request PATH [--wait S]` (box side, root): path must be absolute, no `..`, resolve (symlinks followed) to a regular file under `/srv/mirror` or `/srv/single`. Else error JSON, exit 5.
- Writes `/var/lib/awto-filehash/requests/<id>.json` and starts `awto-filehash@<fs>.service` (`--no-block`; no-op if running).
- Each pass serves its filesystem's requests first: not subject to the run window, pressure back-off or settle window; subject to the budget (rest stays queued).
  - Serving = read the file; unhashed or stale → hash and write xattrs; fresh → re-verify (match updates `verified_at`; mismatch = suspect).
- Result: `/var/lib/awto-filehash/results/<id>.json` (the `get` record plus `id`, `outcome` = hashed | verified | suspect | settling, or `state: error`); results unread after 24 h are deleted.
- Without `--wait`: prints `{"id", "state": "queued"}`, exit 0. With `--wait S`: polls every 1 s up to `min(S, 1020)`; prints the result and exits like `get`; on timeout prints `state: pending`, exit 4.
  - 1020 s = worst case for a request: a pass just started (720 s) + 5 min gap.

## Heartbeat (lag and stopped-daemon detection)
- File `/var/lib/awto-filehash/<name>.json`, rewritten atomically at the end of every pass.

| Field | Meaning |
|---|---|
| `started`, `finished` | epoch seconds of the pass |
| `complete` | `false` = budget hit, hash backlog remains |
| `hashed`, `fresh`, `settling`, `errors` | files per outcome this pass |
| `backlog` | stale files not reached this pass |
| `oldest_backlog_age_s` | age (since mtime) of the oldest unhashed or stale file seen |
| `reverified`, `reverify_due` | re-verified this pass; due and not yet re-read |
| `suspect_count`, `suspects` | files with unexplained content change; list capped at 50 |
| `pauses`, `paused_s` | pressure back-off episodes and total seconds paused |
| `requests` | spool requests served this pass |
| `window`, `note` | run window; `outside run window` when the pass did nothing |
| `interval_s` | expected pass-to-pass time, used for the stall check |

- `status` output: `mirror: last pass ended 212s ago (budget hit): hashed 41, fresh 0, settling 0, errors 0, backlog 90211 (oldest 604800s); reverified 0 (due 0), paused 3x/48s, requests 0`.
- Prefix `STALLED` = no pass ended in 2 × `interval_s` (service stopped, failed or starved).
- `no heartbeat: never ran` = timer not installed or first pass unfinished.
- Outside the window the heartbeat keeps the last real pass's counters and updates `finished`, `note`.

## Not built
- Network API for clients that cannot read xattrs (SMB, hosts without NFS), and a network path for rehash requests (today: ssh to the box). Decision pending, see #390.
- Reverse lookup (`sha256` → paths). Needs an index; the xattrs only answer path → hash.
- fs-verity for sealed archives: needs `CONFIG_FS_VERITY` (not enabled) and a test against bees.

## Alternatives checked
- shatag/cshatag: same xattr idea; not packaged for Fedora, maintenance unverified.
- hashdeep/rhash: write hash files, not xattrs.
- git-annex, restic, Kopia: content-addressed stores that own the layout.
- Btrfs checksums: per block, integrity only.
