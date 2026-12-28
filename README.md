# ext4mount 0.3 (experimental)

Ext2/ext3/ext4 partitions as drive letters.

> **Warning:** Writing and formatting have **NOT** been tested on Windows.
> Back up anything you care about, and try it on an image or a spare USB stick first.

## Requirements

- 64-bit Windows 10 or 11
- [WinFsp](https://winfsp.dev) installed first

## Try it on an image first

No installation, no administrator rights:

```console
ext4mount.exe create-image C:\test\linux.img 512
ext4mount.exe mount C:\test\linux.img X:
```

## Install

Run `install.cmd` (asks for administrator rights once). This also upgrades 0.1 and 0.2.
Each ext partition appears as a drive from `L:` onward. Copying, editing and deleting
then need no admin rights.

Options:

```console
ext4mount.exe install [--read-only] [--all-users]
```

By default only the installing account can use the drives.

Recommended: turn off Windows Fast Startup (Control Panel → Power Options →
"Choose what the power buttons do"), and do not hibernate Windows before booting Linux.

## Format

Always asks for administrator rights.

```console
ext4mount.exe list
ext4mount.exe format <disk> <partition> <ext2|ext3|ext4> [label]
```

You must type `FORMAT` to confirm. Only partitions of Linux type are accepted.
To give an empty partition that type, in an administrator `diskpart`:

```text
list disk / select disk N / list partition / select partition M
GPT disks: set id=0FC63DAF-8483-4772-8E79-3D69D8477DE4
MBR disks: set id=83
```

**Check the disk and partition numbers twice. Formatting erases the partition.**

## Journaling

On ext3 and ext4 every change, file contents included, is written to the volume's
journal first. Changes are saved every few seconds and when a program flushes.
After a crash or power cut, the next mount (in Windows or Linux) completes or discards
the interrupted save. The last few seconds of work can be lost, but the file system
stays consistent. A large copy that was interrupted can leave a partial file.

This needs a drive that honours cache flushes; some USB sticks do not.
Writing data twice makes it slower.

ext2 has no journal: after a crash, run `e2fsck -f` from Linux.

## When a drive is read-only (the log says why)

- Linux was not shut down cleanly or is hibernated
- The volume needs a check
- The journal uses `fast_commit` or is external
- The file system uses `inline_data`, `bigalloc`, `casefold`, encryption, quota, `verity` or `mmp`

Boot Linux, shut it down properly, or run `e2fsck`.

## Good to know

- Stop the service (administrator) or shut down before unplugging a disk or changing partitions.
- Files and folders reached through a Linux symlink are read-only. Deleting a link removes only the link.
- New files get the owner of the folder they are in (mode 644, folders 755).
- Linux permissions are not enforced for the Windows user.
- No LVM, Linux RAID or LUKS.
- Log: `C:\Program Files\Ext4Mount\ext4mount.log`

## Uninstall

Run `uninstall.cmd`.

## Source and licence

GPL-3.0-or-later.

- **Build** (mingw-w64): `E2SRC=<e2fsprogs 1.47.2> sh build.sh`
- **Tests:** `E2=<native e2fsprogs build> sh test/run.sh` (and `test/crash.sh`)
- Uses libext2fs from e2fsprogs 1.47.2 (LGPL-2), https://github.com/tytso/e2fsprogs
- Inspired by Ext4Windows by Mateuscruz19
- WinFsp – Windows File System Proxy, Copyright (C) Bill Zissimopoulos, https://github.com/winfsp/winfsp
