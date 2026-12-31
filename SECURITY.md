# Security

## Reporting a problem

Please report security problems privately, with **Report a vulnerability** on the
repository's Security tab, not in a public issue. Include the version
(`ExtWindows version`), what happens, and a disk image that shows it if you can.

Only the latest version is supported.

## What is trusted

- A disk that is plugged in is **not** trusted. It is parsed in a restricted process.
- Administrators are trusted. Only they can install, format and
  make a partition read-only or writable again. Formatting can erase Windows data
  partitions, so check the disk and partition numbers before confirming.
- Users who may access the drives can read and write them, unless an administrator
  made a partition read-only. Linux permissions are not enforced for them.

## Known limits

- libext2fs is not written to withstand hostile disks. Fuzzing has found places where
  it reads or writes past a buffer; the known ones are guarded against in `efs.c`.
  Expect more, and do not plug in disks you have no reason to trust.
- The restricted process can read what every Windows user can read. It is not an
  AppContainer.
- A damaged disk can delay the service for up to five minutes per operation.
- The executable is not code signed. Check it against `SHA256SUMS.txt` from the
  build that produced it.
