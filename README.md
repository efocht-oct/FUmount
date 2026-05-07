# FUmount

FUmount provides two FUSE passthrough filesystems that mirror a source directory while allowing **execution of files even when the source directory resides on a `noexec` mount**.

- `fumount` uses the high-level FUSE API and mirrors a source directory onto a separate mountpoint.
- `fumount2` uses the low-level FUSE API and can mount a directory on top of itself.

## How it works

The Linux kernel enforces `noexec` **per mount**, not per file. When a filesystem is mounted with `noexec`, the kernel blocks `execve()` against paths on that mount — but `open()` and `read()` still work normally.

FUmount creates a **separate FUSE mount** with its own mount flags. The FUSE daemon reads source file data via ordinary file descriptors (unaffected by `noexec`). When the kernel checks `execve()` against a path under the FUmount mountpoint, it consults the *FUSE mount's* flags — not the source mount's — and allows execution.

```
/mnt/data         ← mounted with noexec; execve() blocked here
    └── tool

/mnt/exec         ← FUmount mirror; execve() allowed
    └── tool      ← same content, executable
```

Both filesystems are fully transparent read-write passthrough implementations. Reads, writes, permissions, timestamps, extended attributes, symlinks, hard links, renames, and directory operations are forwarded to the real source directory.

> **Note:** Non-root FUSE mounts have `nosuid` and `nodev` enforced by the kernel regardless of mount options. setuid binaries run through FUmount will not gain elevated privileges.

## Prerequisites

| Package | Purpose |
|---|---|
| `libfuse3-dev` | FUSE 3 development headers and library |
| `fuse3` | FUSE 3 utilities (`fusermount3`) and kernel module |
| `pkg-config` | Compile flag resolution |
| `gcc` | C compiler |

**Debian / Ubuntu:**
```bash
sudo apt install libfuse3-dev fuse3 pkg-config gcc
```

**Fedora / RHEL:**
```bash
sudo dnf install fuse3-devel fuse3 pkg-config gcc
```

**Arch Linux:**
```bash
sudo pacman -S fuse3 pkg-config gcc
```

The `fuse` kernel module must be loaded (`modprobe fuse`) and your user must be a member of the `fuse` group (or run as root):
```bash
sudo usermod -aG fuse "$USER"   # then log out and back in
```

## Building

```bash
make
```

The binaries `fumount` and `fumount2` are produced in the current directory. To install system-wide:

```bash
sudo make install   # installs to /usr/local/bin/fumount
```

To remove:
```bash
sudo make uninstall
```

For statically linked binaries, use:
```bash
make static
```

This builds `fumount-static` and `fumount2-static`. Note that libfuse still relies on glibc facilities such as `dlopen`, so these binaries are not fully self-contained in the musl-style sense and may still depend on compatible glibc runtime components.

## Usage

### `fumount`

```
fumount --source=<dir> <mountpoint> [options]
```

### Required argument

| Argument | Description |
|---|---|
| `--source=<dir>` | The source directory to mirror |

The mountpoint must already exist before mounting.

### `fumount2`

```
fumount2 [options] <mountpoint>
fumount2 -o source=<dir> <mountpoint>
```

`fumount2` uses the low-level FUSE API and opens the source directory with `O_PATH` before mounting. That lets it resolve all later operations against the underlying directory even after the mount is in place.

If `-o source=<dir>` is omitted, `fumount2` uses `<mountpoint>` itself as the source directory. That means it can overmount a directory on top of itself.

| Option | Description |
|---|---|
| `-o source=<dir>` | Source directory to mirror. Defaults to `<mountpoint>` |
| `-o timeout=<N>` | Attribute and entry cache timeout in seconds |
| `-f` | Run in foreground |
| `-d` | Debug output |
| `-s` | Single-threaded mode |
| `-o allow_other` | Allow other users to access the mount |

### Common FUSE options

| Option | Description |
|---|---|
| `-f` | Run in foreground (Ctrl-C to unmount) |
| `-d` | Debug output — prints every FUSE call (implies `-f`) |
| `-s` | Single-threaded mode |
| `-o allow_other` | Allow other users to access the mount (requires `user_allow_other` in `/etc/fuse.conf`) |

### Unmounting

```bash
fusermount3 -u <mountpoint>
```

Or, if running with `-f`, press `Ctrl-C`.

If unmounting reports `Device or resource busy`, make sure no shell, process, or file descriptor is still using the mountpoint. As a fallback, a lazy unmount works:

```bash
fusermount3 -uz <mountpoint>
```

Use lazy unmount with care. If the FUSE daemon exits before the mount fully detaches, the stale mount can temporarily obscure the real directory until the system drops the remaining references.

## Examples

### Basic mount

```bash
mkdir -p /mnt/exec
fumount --source=/mnt/data /mnt/exec
ls /mnt/exec          # mirrors /mnt/data
fusermount3 -u /mnt/exec
```

### Executing binaries from a noexec source

```bash
# Set up a noexec tmpfs with a test binary
sudo mount -t tmpfs -o noexec,size=64m tmpfs /mnt/noexec
cp /bin/busybox /mnt/noexec/tool
chmod +x /mnt/noexec/tool

# Verify noexec is enforced
/mnt/noexec/tool echo hello   # → Permission denied

# Mount FUmount and execute through it
mkdir -p /mnt/exec
fumount --source=/mnt/noexec /mnt/exec
/mnt/exec/tool echo hello     # → hello

# Clean up
fusermount3 -u /mnt/exec
sudo umount /mnt/noexec
```

### Foreground / debug mode

```bash
fumount --source=/srv/data /mnt/exec -f -d
```

### Mount a directory on top of itself with `fumount2`

```bash
# Overmount the same directory
fumount2 /mnt/noexec

# Or make the source explicit
fumount2 -o source=/mnt/noexec /mnt/noexec
```

This is the main reason `fumount2` exists. It is useful for scratch locations or dedicated test directories where you need mount-over-self behavior.

### Safer `fumount2` pattern: separate mountpoint

```bash
mkdir -p /tmp/exec-view
fumount2 -o source=/mnt/noexec /tmp/exec-view
```

This gives you the low-level implementation without the operational risk of covering the original directory path.

### Allow access by other users

```bash
# First enable user_allow_other in /etc/fuse.conf:
# echo 'user_allow_other' | sudo tee -a /etc/fuse.conf

fumount --source=/srv/data /mnt/exec -o allow_other
```

### Run as root (grants access to all files)

```bash
sudo fumount --source=/root/private /mnt/exec
```

## Security considerations

- **`noexec` is a policy control, not a security boundary.** Any user who can mount a FUSE filesystem (or copy a binary to a writable location) can bypass `noexec`. FUmount makes this explicit and convenient. Do not rely on `noexec` as the sole security mechanism against determined local users.
- **`nosuid` and `nodev` are enforced** on non-root FUSE mounts by the kernel and cannot be overridden. Setuid binaries executed through FUmount will not gain elevated privileges.
- **`allow_other`** exposes the mount to all users on the system. Use with care and only when needed.
- FUmount operates entirely in userspace. The FUSE daemon process runs as the mounting user and can only access files that user could already access directly.
- **Do not overmount login-critical paths with `fumount2` unless you are prepared to recover them.** Overmounting places like `HOME`, remote-desktop working directories, SSH-dependent paths, or other session-critical directories is risky. If the session dies or the daemon exits while references still exist, login and application startup can fail until the stale mount is removed.
- **Overmounting NFS-backed home directories is especially risky.** If a stale FUSE mount remains on top of `HOME`, the underlying NFS directory can appear to vanish or show misleading ownership and mode information until the FUSE layer is detached.
- Prefer a **separate mountpoint** whenever possible. Treat mount-over-self as a specialized tool for controlled environments, not a default workflow.

## License

Public domain / Unlicense. Use freely.
