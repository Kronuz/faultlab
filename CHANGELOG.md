# Changelog

All notable changes to `faultlab`, newest first. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the library has no releases, so
entries are dated.

## 2026-12-29

### Fixed

- **A failed ordering point never happened.** When a fault failed `order_files_and_directory`
  before its effect and none of its faultfs files had staged, `drop_last_mark` popped the newest
  mark, which another thread's point (`sync_data` on macOS plain, or its own ordering point) may
  have pushed meanwhile, so a crash could reorder what that point ordered. Each point now has an
  identity no later point reuses, and `drop_mark` erases only its own: the pushes it would have
  ordered wait for the next point, with their bytes at it, and the later points keep their order.
  A point a full sync already settled drops nothing; the names that settle made durable stay so.
  `test/model_test.cc` compares the crash outcomes, over every coin sequence, with a run without
  the failed points: up to three points in flight, every check order and failing subset.
- **A point whose listed file's stage fails never happened either.** A fault on a listed faultfs
  file's stage (or a foreign file's sync) threw out of `order_files_and_directory` before its
  drop, so the point kept its mark and a crash kept ordering what came before it ahead of what
  came after. The call now drops the point unless an earlier listed file staged, as a failed
  directory check does.

### Fixed (tooling)

- `faultlab_memory_io_gen` (`FAULTLAB_REGENERATE_MEMORY_IO=ON`) builds again: journal's `MemoryIO` is abstract
  against the current IO seam (`flush_device`), so the generator drives its `Disk` and `MemoryFile` directly.

### Tested

- `filesystem::barrier` records a pushed file's later write at its point (`order_pushed`); a
  case in `test/model_test.cc` fails without it (macOS plain: push, write, `sync_data`).

## 2026-12-27

### Fixed

- **A failed sync keeps every staged epoch reachable.** After a failed `File::sync`, the file's
  dirty flag came from the newest staged entry alone (`fault::keep`: staged bytes differing from
  the durable ones; a drop: current bytes differing from them). With the newest entry equal to
  the durable bytes and an older one different (macOS plain: `x`, `sync_data`, `o`, `sync_data`,
  then the failure), the file went clean and a crash could no longer keep epoch 0's `x`, which it
  could without the fault. The file now stays dirty while anything is staged, so a failed sync
  allows the crash images the same history allows without it. Checked by value in
  `test/faultfs_test.cc`, for keep and drop faults.

## 2026-12-26

### Fixed

- **A failed sync with `keep` measures against the newest ordered bytes.** A failed `File::sync`
  with `fault::keep` lost every page that differed from the durable bytes and read it back as
  them, though a plain sync (macOS) or an ordering point (`order_files_and_directory`, every mode
  and platform) had staged newer bytes (`staged.back()`) that a crash may keep, and it marked the
  file clean so a crash that kept the ordering point dropped them. It now loses only the pages
  that differ from the newest staged bytes (else the durable ones, as before) and stays dirty
  while staged bytes differ from the durable ones. A file with nothing staged behaves as before;
  one with staged bytes, in full mode too, now keeps them reachable after the fault. Checked by
  value in `test/model_test.cc`, for macOS plain and for every mode after an ordering point.

### Added

- **`syncs_need_device_flush` in the model.** `filesystem::syncs_need_device_flush()` is
  `!persists(call_at(sync_site::file), platform_)`: true for macOS plain only, as completion's
  `syncs_need_device_flush(FlushMode, SyncPlatform)`, and `io::syncs_need_device_flush()` forwards
  to it, so a journal test on `fl::io` takes the no-flush path in full mode exactly where the real
  `PosixIO` would. The recorder forwards the query to its real IO. The completion pin moves to
  completion:202429c; `test/model_test.cc` checks the answer against completion's for every mode
  and platform.

## 2026-12-08

### Changed

- **macOS plain `sync_data` is a barrier in the model.** `call_for(sync_site::data,
  flush_mode::plain, sync_platform::macos)` is `barrier_fsync`, as completion's `sync_call` issues
  it (D198). A plain `File::sync_data` pushes the file's synced bytes and closes an ordering
  epoch, so a crash keeps a later write only with the turn before it; it still persists nothing.
  Every other row of the table is unchanged. See
  [docs/mechanisms/crash-model.md](docs/mechanisms/crash-model.md#plain-and-full-syncs).

## 2026-12-01

### Added

- **`flush_device` in faultfs and the recorder.** completion's `IO::flush_device()` is an op the
  crash model knows (`op::flush_device`, fault-injectable like `sync_directory`). It makes durable
  every byte and name that plain syncs pushed and everything an ordering point staged, leaving
  later unsynced ops to the crash; with nothing pushed (full mode) it changes nothing. The recorder records it as an event and replays it on
  the real and shadow IO. See
  [docs/mechanisms/crash-model.md](docs/mechanisms/crash-model.md#device-flush).

### Changed

- completion is pinned at 9ca83cc, where `PosixIO` requires a `FlushMode`.

## 2026-11-24

### Added

- **Plain and full syncs in faultfs.** `filesystem::set_flush_mode(flush_mode, sync_platform)`
  names completion's flush mode (`full`, `plain`) and the platform (`macos`, `linux_kernel`,
  `other`), and `sync_call_at(sync_site)` the call each sync site makes: F_FULLFSYNC, fsync,
  F_BARRIERFSYNC or fdatasync, as completion's PosixIO makes them. On macOS a plain fsync
  survives `kill()` but `crash()` may drop it like unsynced data, ordered ahead of the next
  ordering point; a plain directory sync makes nothing durable. F_FULLFSYNC, and fsync and
  fdatasync off macOS, persist as every sync did. The default is `full` on the host, so a user
  that sets no mode sees no change. `File::sync_data` is now modeled as its own call (fdatasync
  on Linux), with the same effect as `sync`. The table is in
  [docs/mechanisms/crash-model.md](docs/mechanisms/crash-model.md#plain-and-full-syncs).

### Changed

- A file sync that persists settles the files staged with no ordering point (a plain sync's
  push, or a file staged after another thread's directory sync settled its point), as a
  directory sync already did: both are a device flush.
