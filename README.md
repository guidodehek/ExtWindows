# ExtWindows

Mount ext2, ext3 and ext4 partitions in Windows Explorer as drive letters, using
[WinFsp](https://winfsp.dev) and libext2fs.

> **Warning:** Writing to and formatting Linux filesystems have not been tested on
> every device. Back up important data and test with a spare USB device before relying
> on ExtWindows for valuable data.

## Requirements

- 64-bit Windows 10 or 11
- [WinFsp](https://winfsp.dev) installed before ExtWindows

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
ExtWindows.exe install [--current-user] [--read-only]
ExtWindows.exe uninstall
```

By default, all interactive users can access mounted drives. Use `--current-user`
to restrict the mounted-drive ACL to the installing account. The `--all-users`
option is also accepted explicitly.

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
sync. A normal unmount is refused while ExtWindows still has open file or
directory handles. The command reports the paths of tracked open files and
directories to help identify what is keeping the volume busy.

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
ExtWindows.exe format <disk> <partition> <ext2|ext3|ext4> [label] [-y]
```

The `list` command displays disks and partitions. The command-line formatter
takes the disk number, partition number, filesystem type and an optional label.
You must type `FORMAT` to confirm unless you explicitly pass `-y`.

You can also open the interactive formatter using **Format...** in the
ExtWindows drive context menu. It opens an elevated partition selector; only
partitions of Linux type are accepted.

Format progress reports the elapsed time spent in each filesystem-creation
phase, which can help identify slow stages.

### Preparing a partition

If a partition is not identified as a Linux partition, you can change its type
using DiskPart. Run DiskPart as administrator and select the intended disk and
partition:

```text
list disk
select disk N
list partition
select partition M
```

Then set the partition type. Use the GPT identifier for a GPT disk:

```text
set id=0FC63DAF-8483-4772-8E79-3D69D8477DE4
```

For an MBR disk, use:

```text
set id=83
```

**Check the disk and partition numbers carefully. Formatting erases the
selected partition. Make sure you have selected the correct device before
proceeding.**

## Journaling and data safety

ext3 and ext4 use a journal to help keep filesystem metadata consistent after
an unexpected shutdown. In the common `ordered` journaling mode, metadata is
journaled, while file data is written to its normal location before the
corresponding metadata is committed. Other journaling modes have different
data guarantees.

Journaling helps the filesystem recover to a consistent state after a crash or
power loss; it does **not** guarantee that every recent file change has been
saved. An interrupted write or copy can leave recent data missing or a file
partially written.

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

## Security architecture

The service remains a privileged broker because Windows requires privileged
access to physical disks and the WinFsp mount device. Filesystem metadata is
not parsed in that LocalSystem process during automatic mounting.

For each eligible partition, the service starts a separate filesystem worker
under a restricted, **low-integrity LocalService** token with its privileges
disabled and a restrictive SID list. The worker performs the ext2/3/4 probing,
libext2fs operations, journal handling and directory/file parsing. It
receives no physical-disk handle (the child is started without inherited
handles). It can request block I/O only through a private, per-worker named
pipe. The service verifies the connected process identity and restricted
token before accepting requests.

The broker obtains partition offsets and lengths from the Windows disk-layout
API, not by parsing filesystem structures. It reads only the fixed ext magic
and UUID fields to verify the worker's initial response and detect media
replacement; it does not follow filesystem pointers or interpret variable
metadata. Automatic mounting is limited to Linux-type partitions (MBR type
`0x83` or the GPT Linux Data type). Partition ranges are checked against the
physical device length, overlapping entries are rejected (apart from the MBR
extended-partition container), and every brokered read and write is checked
against the assigned partition. Sector rounding for raw disk transfers is
also kept inside both the partition and device boundaries.
The broker independently enforces whether writes are allowed, including
read-only installations and read-only fallbacks.

The worker pipe uses bounded, overlapped I/O. If the worker stops responding
or violates the protocol, the broker terminates it and fails the affected
filesystem operation. This separates parser compromise from direct access to
the LocalSystem disk broker, but it does not make filesystem parsing risk-free:
a compromised worker can still damage the filesystem on its assigned
partition by issuing permitted in-partition writes. Keep backups and test
write support with nonessential media.

## Notes and limitations

- Stop the ExtWindows service (as administrator), or shut down Windows, before
  unplugging a disk or changing its partitions.
- Files and directories reached through a Linux symbolic link are read-only.
  Deleting a symbolic link removes the link itself, not its target.
- New files and directories are created with Linux mode `0777`. Formatting
  also sets the root directory and `lost+found` to `0777`.
- Linux mode bits are stored on disk, but Windows access is governed by the
  WinFsp security descriptor. POSIX mode `0777` does not bypass Windows
  account permissions.
- LVM, Linux RAID and LUKS are not supported.
- Log file: `C:\\Program Files\\ExtWindows\\ExtWindows.log`

## Uninstall

Run `uninstall.cmd` as an administrator.

## Source and licence

ExtWindows is licensed under **GPL-3.0-or-later**.

- **Build** (mingw-w64): `E2SRC=<e2fsprogs 1.47.2> sh build.sh`
- **Tests:** `E2=<native e2fsprogs build> sh test/run.sh` and
  `sh test/crash.sh`
- Uses libext2fs from [e2fsprogs 1.47.2](https://github.com/tytso/e2fsprogs)
  (LGPL-2).
- Inspired by Ext4Windows by Mateuscruz19.
- WinFsp – Windows File System Proxy, Copyright (C) Bill Zissimopoulos:
  https://github.com/winfsp/winfsp
