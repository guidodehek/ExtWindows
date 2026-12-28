# ExtWindows 0.4 changes

- Renamed the service, executable output, install directory, log and user-facing text to ExtWindows.
- Added a service-local named-pipe command for safe, non-elevated user unmount requests.
- Added `ExtWindows.exe unmount X:` and an Explorer drive context-menu entry filtered to ext4 volumes.
- Refuse interactive unmount while file or directory handles are still open; perform a final sync before shutdown.
- Temporarily remove the raw Windows drive-letter mount point only when its volume extent exactly matches the mounted partition, then restore the original drive letter on unmount.
- Migrate the previous `Ext4Mount` service identity during installation/upgrade.
