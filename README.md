# ExtWindows

Mount ext2/ext3/ext4 partitions in Windows Explorer as drive letters, using WinFsp
and libext2fs.

> **Warning:** Writing and formatting have **not** been tested on every device.
> Back up anything important and test on a spare USB device before relying on important data.

## Requirements

- 64-bit Windows 10 or 11
- [WinFsp](https://winfsp.dev) installed first

The source archive does not contain a prebuilt executable. Build `dist\ExtWindows.exe`
with the instructions in [Source and licence](#source-and-licence), then run the scripts
from the `dist` directory. After installation, the installer adds the installed
`ExtWindows.exe` directory to the system PATH, so new Command Prompt windows can run
`ExtWindows` from any working directory. Open a new terminal after installing.

## Install

Run `install.cmd` as an administrator. The installer registers the ExtWindows service,
adds the installed executable directory to the system PATH, and adds a machine-wide
**ExtWindows** drive context menu with **Version**, **Format...**, and **Unmount**
commands. The service automatically mounts detected ext partitions using the first
available drive letter from `L:` onward. Version and Unmount keep their console
results visible until you press Enter. Format opens the interactive elevated formatter.

```console
ExtWindows.exe install [--current-user] [--read-only]
ExtWindows.exe uninstall
```

By default all interactive users can access the mounted drives. Use `--current-user` to
restrict the mounted-drive ACL to the installing account. The `--all-users` option is
also accepted explicitly.

Automatic mounting is performed by the ExtWindows service when Linux partitions are
detected. There is no manual image-mount command; use **Unmount** in the drive context
menu or `ExtWindows.exe unmount L:` to disconnect an ExtWindows drive.

The executable's Windows version information identifies `guidodehek` as its company.
This metadata is not a digital signature; Windows UAC will continue to show an unknown
publisher until the executable is signed with a trusted Authenticode certificate.

When ExtWindows mounts a partition that Windows has exposed as a raw drive letter
(for example `D:`), it attempts to remove that raw drive-letter mount point while the
ExtWindows mount is active. The underlying volume/device is not deleted. The original
drive-letter mount point is restored when the ExtWindows volume is unmounted. If
Windows refuses to remove or restore the mount point, the event is written to the log.

## Unmount

Use the command line to unmount a drive:

```console
ExtWindows.exe unmount L:
ExtWindows.exe version
ExtWindows.exe check-updates
```

Unmount performs a final filesystem sync before stopping the WinFsp dispatcher. It refuses
the request while ExtWindows still has open file or directory handles; close files and
Explorer windows using the drive, then try again. The raw Windows drive letter, if one
was hidden, is restored after unmount.

## Formatting and inspection

These commands require an administrator:

```console
ExtWindows.exe list
ExtWindows.exe format <disk> <partition> <ext2|ext3|ext4> [label] [-y]
```

You must type `FORMAT` to confirm unless you explicitly pass `-y`. The interactive formatter opens an elevated partition selector. Only partitions of Linux
type are accepted. Format progress reports the elapsed time
spent in each filesystem-creation phase, which helps identify slow stages. To give
an empty partition that type, use `diskpart` as administrator:

```text
list disk / select disk N / list partition / select partition M
GPT disks: set id=0FC63DAF-8483-4772-8E79-3D69D8477DE4
MBR disks: set id=83
```

**Check the disk and partition numbers twice. Formatting erases the partition.**

## Journaling

On ext3 and ext4 every change, file contents included, is written to the volume's
journal first. Changes are saved every few seconds and when a program flushes. After a
crash or power cut, the next mount (in Windows or Linux) completes or discards the
interrupted save. The last few seconds of work can be lost, but the filesystem stays
consistent. A large copy that was interrupted can leave a partial file.

This needs a drive that honours cache flushes; some USB sticks do not. Writing data
twice makes it slower.

ext2 has no journal: after a crash, run `e2fsck -f` from Linux.

## When a drive is read-only (the log says why)

- Linux was not shut down cleanly or is hibernated
- The volume needs a check
- The journal uses `fast_commit` or is external
- The filesystem uses `inline_data`, `bigalloc`, `casefold`, encryption, quota,
  `verity` or `mmp`

Boot Linux, shut it down properly, or run `e2fsck`.

## Good to know

- Stop the service (administrator) or shut down before unplugging a disk or changing partitions.
- Files and folders reached through a Linux symlink are read-only. Deleting a link removes only the link.
- New files and directories are created with Linux mode **0777**. Formatting sets the root directory and `lost+found` to **0777** as well. This grants read, write and execute to owner, group and others; execute is included because you requested the exact mode 777.
- Linux mode bits are stored on disk, but Windows access is governed by the WinFsp security descriptor; POSIX mode 0777 does not bypass Windows account permissions.
- No LVM, Linux RAID or LUKS.
- Log: `C:\Program Files\ExtWindows\ExtWindows.log`

## Uninstall

Run `uninstall.cmd`.

## Source and licence

GPL-3.0-or-later.

- **Build** (mingw-w64): `E2SRC=<e2fsprogs 1.47.2> sh build.sh`
- **Tests:** `E2=<native e2fsprogs build> sh test/run.sh` (and `test/crash.sh`)
- Uses libext2fs from e2fsprogs 1.47.2 (LGPL-2), https://github.com/tytso/e2fsprogs
- Inspired by Ext4Windows by Mateuscruz19
- WinFsp – Windows File System Proxy, Copyright (C) Bill Zissimopoulos, https://github.com/winfsp/winfsp
