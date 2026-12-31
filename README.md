# ExtWindows

Mount ext2, ext3 and ext4 partitions in Windows Explorer as drive letters, using
[WinFsp](https://winfsp.dev) and libext2fs.

> **Warning:** Writing to and formatting Linux filesystems have not been tested on
> every device. Back up important data and test with a spare USB device before relying
> on ExtWindows for valuable data.

## Requirements

- [WinFsp](https://winfsp.dev) installed before ExtWindows
- 64-bit Windows 10 or 11

The source archive does not include a prebuilt executable. Build
`dist\\ExtWindows.exe` using the instructions in
[Source and licence](#source-and-licence), then run the installation scripts from
the `dist` directory.

After installation, ExtWindows adds the installed executable directory to the
system `PATH`. Open a **new** Command Prompt or terminal window to run
`ExtWindows` from any working directory.

## Installation

Run `install.cmd` as an administrator. The installer:

- Registers the ExtWindows service.
- Adds the installed executable directory to the system `PATH`.
- Adds a machine-wide **ExtWindows** drive context menu with **Version**,
  **Format...** and **Unmount** commands.

The service automatically mounts detected Linux partitions, assigning the first
available drive letter starting at `L:`. The **Format...** menu item opens the
interactive formatter with administrator privileges. The **Version** and
**Unmount** menu commands keep their console output visible until you press Enter.

The installer supports these commands:

```console
ExtWindows.exe install [--current-user | --all-users] [--read-only]
ExtWindows.exe uninstall
```

By default every user who is signed in can read and write the mounted drives.
`--current-user` limits them to the installing account. If you elevate with a
different administrator account, that means the administrator's account; pass the
intended user's SID as the argument instead. With `--read-only` nothing is ever
written, whatever the settings below say.

### Writing

Partitions are mounted **writable**. An administrator can make one read-only, and
undo that:

```console
ExtWindows.exe deny-write L:
ExtWindows.exe allow-write L:
```

The drive menu has the same commands (**Make read-only**, **Allow writing**). The
choice is stored per file system (by UUID) and the drive is mounted again.
`install --read-only` mounts everything read-only, for looking at a disk without
changing it.

Linux permissions are not enforced for Windows users. Anyone who can access a
Linux system partition can change any file in that installation, including
passwords and programs that run as root. Make such partitions read-only unless
you need to write to them.

There is no manual image-mount command. Linux partitions are mounted automatically
by the service when detected. To disconnect an ExtWindows drive, use **Unmount**
in its drive context menu or run `ExtWindows.exe unmount L:`.

### Windows drive letters

When ExtWindows mounts a partition that Windows has exposed under a raw drive
letter (for example, `D:`), it attempts to remove that raw drive-letter mount
point while the ExtWindows mount is active. The underlying volume or device is
not deleted. The original drive-letter mount point is restored when the
ExtWindows volume is unmounted. If Windows refuses to remove or restore the
mount point, the event is recorded in the log.

## Unmounting

Unmount a drive with:

```console
ExtWindows.exe unmount L:
```

Before stopping the WinFsp dispatcher, ExtWindows performs a final filesystem
sync. A normal unmount is refused while files on the drive are open, and lists
them. Open folders, such as an Explorer window showing the drive, do not block it.

A user allowed to access the mounted drive can perform a normal unmount without
elevation. In the default all-users installation, this means any interactive user;
with `--current-user`, it means the installing account. Administrators can also
perform normal unmounts. If a raw Windows drive letter was hidden when the partition
was mounted, ExtWindows attempts to restore it after unmounting.

### Force unmount

If you cannot close the remaining handles, you can bypass the open-handle check
with `-f`:

```console
ExtWindows.exe unmount L: -f
ExtWindows.exe unmount -f L:
```

**Force unmount requires an administrator account. Use it with care.**
Applications may still be using files on the volume. Forcing the unmount can
interrupt those applications and may cause pending writes or other data to be
lost. Whenever possible, close the files and applications and use a normal
unmount instead.

## Formatting and inspection

These commands require administrator privileges:

```console
ExtWindows.exe list
ExtWindows.exe format                  # choose a drive from a list
ExtWindows.exe format E: ext4 mylabel
ExtWindows.exe format <disk> <partition> <ext2|ext3|ext4|ntfs|exfat|fat32|fat> [label] [-y]
```

`ExtWindows.exe format` shows one numbered list of the drives that can be
formatted, with their letter, size, file system, label and model; enter a number
or a drive letter. You can also name the drive by its letter, including an ext
drive that ExtWindows shows in Explorer, or by the disk and partition numbers
that `list` displays, which also reaches partitions without a letter. You must
type `FORMAT` to confirm unless you explicitly
pass `-y`.

You can format a Windows data partition (NTFS, exFAT, FAT) as ext, and an ext
partition as NTFS, exFAT or FAT. The partition type is changed to match. NTFS,
exFAT and FAT are created by Windows itself. FAT32 is limited to 32 GB and FAT
to 4 GB. System, boot, recovery, reserved and hidden partitions are refused, as
is the partition Windows runs from.

A drive formatted as a whole, without a partition table, can also be formatted.
For ext2/3/4 an MBR table with one partition is created first; such a table
covers at most 2 TiB with 512-byte sectors. NTFS, exFAT and FAT are written over
the whole drive, which then needs a drive letter beforehand.

**Format...** in the ExtWindows context menu of a drive opens the formatter
with that drive already selected. If it cannot be formatted, such as the Windows
drive, the list is shown instead.

Format progress reports the elapsed time spent in each filesystem-creation
phase, which can help identify slow stages.

## Journaling and data safety

ext3 and ext4 use a journal to keep the filesystem consistent after an
unexpected shutdown. ExtWindows writes blocks that were free before the change,
such as the contents of a new file, straight to their normal location, as
Linux's `ordered` mode does. It flushes them before committing the metadata that
points to them. Everything else, including rewritten parts of existing files,
goes through the journal first.

Journaling helps the filesystem recover to a consistent state after a crash or
power loss; it does **not** guarantee that every recent file change has been
saved. An interrupted write or copy can leave recent data missing or a file
partially written. File data written by programs is not held back in Windows'
write cache; files that are only read remain cached. ExtWindows commits pending
changes about every 250 ms while a volume is dirty, after at
most 32 MiB of journal data, when a program flushes a file, and on unmount. File closes do not force a
transaction; metadata from many small files is grouped into the next commit. Copy progress can briefly get ahead
of physical device writes between commits, then pause while pending journal
data is written. Unmount the drive before unplugging it.

A device must honour cache-flush requests for the strongest durability
guarantees. Some USB storage devices do not reliably honour them.

ext2 has no journal. After an unclean shutdown, check an ext2 filesystem from
Linux with:

```console
e2fsck -f /dev/<device>
```

Do not run filesystem repair tools on a volume while it is mounted.

## Why a volume may be read-only

ExtWindows may mount a filesystem read-only when it detects conditions that
make writing unsafe or unsupported. The log records the reason. Examples
include:

- Linux was not shut down cleanly, or the volume is hibernated.
- The volume needs a filesystem check.
- The journal uses `fast_commit` or is external.
- The filesystem uses unsupported features such as `inline_data`,
  `bigalloc`, `casefold`, encryption, quota, `verity` or `mmp`.

When appropriate, boot Linux and shut it down cleanly, or run `e2fsck` from
Linux after ensuring the filesystem is unmounted.

## Notes and limitations

- Stop the ExtWindows service (as administrator), or shut down Windows, before
  unplugging a disk or changing its partitions.
- Files and directories reached through a Linux symbolic link are read-only.
  Deleting a symbolic link removes the link itself, not its target.
- New files are created with Linux mode `0666` and new directories with `0777`, so
  every Linux user can read and write them. Formatting also sets the root
  directory and `lost+found` to `0777`. Existing files keep their permissions.
- Linux mode bits are stored on disk, but Windows access is governed by the
  WinFsp security descriptor. POSIX mode `0777` does not bypass Windows
  account permissions.
- LVM, Linux RAID and LUKS are not supported.
- Log file: `C:\\Program Files\\ExtWindows\\ExtWindows.log`

## How the service is protected

The service runs as LocalSystem and does the disk I/O for one partition at a time.
The file system is parsed by a second process with a restricted LocalService token,
low integrity, a memory limit, no dynamic code and a time limit per operation. A
Windows Firewall rule keeps the program off the network. The restricted process can
still read files that every Windows user can read. See `SECURITY.md`.

## Uninstall

Run `uninstall.cmd`, or `ExtWindows.exe uninstall`. This removes the service, the
drive menu, the `PATH` entry, the firewall rule, the settings, and the
`C:\Program Files\ExtWindows` folder including the log. The folder disappears a
few seconds after the command finishes. WinFsp is not removed.

## Source and licence

ExtWindows is licensed under **GPL-3.0-or-later**.

- **Build** (mingw-w64): `E2SRC=<e2fsprogs 1.47.4> sh build.sh`
- **Tests:** `E2=<native e2fsprogs build> sh tests/run.sh` and
  `sh tests/crash.sh`
- Uses libext2fs from [e2fsprogs 1.47.4](https://github.com/tytso/e2fsprogs)
  (LGPL-2).
- Inspired by Ext4Windows by Mateuscruz19.
- WinFsp – Windows File System Proxy, Copyright (C) Bill Zissimopoulos:
  https://github.com/winfsp/winfsp
