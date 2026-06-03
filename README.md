# Linux Filesystem Event Monitor

Real-time filesystem event monitor using the Linux
inotify kernel API. Watches directories for changes
and reports events as they happen.

## What is inotify?

inotify is a Linux kernel subsystem that provides
filesystem event notifications. Instead of polling
for changes (checking every N seconds), applications
register watches with the kernel and are notified
instantly when events occur.

Used by: VS Code, systemd, Dropbox, build systems,
log monitors, security tools.

## How it Works
```text
Application          Linux Kernel
│                     │
├─ inotify_init1() ──→│ Create inotify instance (fd)
│                     │
├─ inotify_add_watch()→│ Watch /my/directory
│                     │ Kernel starts monitoring
│                     │
│    File changes!    │
│                     │ Kernel queues event
│                     │
├─ read(fd) ─────────→│ Block until event available
│←─ inotify_event ───│ Kernel writes event to fd
│                     │
├─ Process event      │
│                     │
└─ close(fd) ────────→│ Remove all watches, free resources
```
## Events Monitored

| Event | Description |
|---|---|
| CREATE | File or directory created |
| DELETE | File or directory deleted |
| MODIFY | File content modified |
| CLOSE_WRITE | File closed after writing |
| MOVED_FROM | File moved away from directory |
| MOVED_TO | File moved into directory |
| ATTRIB | Metadata changed (verbose mode) |
| DELETE_SELF | Watched path itself deleted |
| MOVE_SELF | Watched path itself moved |

## Build and Run

```bash
# Build C binary
make

# Watch a directory
./inotify_monitor /path/to/directory

# Watch multiple directories
./inotify_monitor /home/user/src /var/log

# Filter by extension
./inotify_monitor -e .c /home/user/src

# Log to file
./inotify_monitor -l events.log /home/user/src

# Verbose mode (include attribute changes)
./inotify_monitor -v /etc
```

## Example Test

```bash
# Build
make

# Create test directory
mkdir -p /tmp/test_watch

# Terminal 1 - start monitor
./inotify_monitor /tmp/test_watch

# Terminal 2 - trigger events
touch /tmp/test_watch/hello.c
echo "int main() {}" > /tmp/test_watch/hello.c
mv /tmp/test_watch/hello.c /tmp/test_watch/renamed.c
rm /tmp/test_watch/renamed.c
mkdir /tmp/test_watch/subdir
rm -rf /tmp/test_watch

# Watch Python files only
./inotify_monitor -e .py ~/projects

# Terminal 1 Output
mkdir -p /tmp/test_watch
duggi@lima-kerneldev:~/projects/inotify-monitor$ ./inotify_monitor /tmp/test_watch
Watching: /tmp/test_watch (wd=1)

Monitoring started. Press Ctrl+C to stop.

[2026-06-03 11:32:29] CREATE               /tmp/test_watch/hello.c
[2026-06-03 11:32:29] CLOSE_WRITE          /tmp/test_watch/hello.c
[2026-06-03 11:32:38] MODIFY               /tmp/test_watch/hello.c
[2026-06-03 11:32:38] CLOSE_WRITE          /tmp/test_watch/hello.c
[2026-06-03 11:32:45] MOVED_FROM           /tmp/test_watch/hello.c (cookie=123371)
[2026-06-03 11:32:45] MOVED_TO             /tmp/test_watch/renamed.c (cookie=123371)
[2026-06-03 11:32:52] DELETE               /tmp/test_watch/renamed.c
[2026-06-03 11:33:00] CREATE [DIR]         /tmp/test_watch/subdir
[2026-06-03 11:33:00] ATTRIB [DIR]         /tmp/test_watch/subdir
[2026-06-03 11:33:15] DELETE [DIR]         /tmp/test_watch/subdir
[2026-06-03 11:33:15] DELETE_SELF          /tmp/test_watch
Note: watched path removed: /tmp/test_watch
^C
Stopping monitor...
Monitor stopped. Watched 1 directory.
```
## inotify Kernel Limits

```bash
# Maximum watches per inotify instance
cat /proc/sys/fs/inotify/max_user_watches
# default: 8192

# Maximum queued events
cat /proc/sys/fs/inotify/max_queued_events
# default: 16384

# Increase limits if needed
echo 524288 > /proc/sys/fs/inotify/max_user_watches
```

## C Implementations

**C implementation (inotify_monitor.c):**
- Direct syscall usage
- Minimal dependencies
- Maximum performance
- Shows raw kernel API

## Kernel API Reference

```c
// Create inotify instance
int fd = inotify_init1(IN_CLOEXEC);

// Add directory watch
int wd = inotify_add_watch(fd, path, IN_CREATE | IN_DELETE | ...);

// Read events (blocks until event available)
ssize_t n = read(fd, buf, sizeof(buf));

// Parse events from buffer
struct inotify_event *event = (struct inotify_event *)buf;

// Remove watch
inotify_rm_watch(fd, wd);

// Cleanup
close(fd);
```
## Architectural Highlights

This implementation prioritizes robust systems engineering principles to prevent common memory and state-corruption bugs found in basic `inotify` implementations:

* **Zero-Polling Architecture:** Uses fully blocking `read()` syscalls to consume 0% CPU while waiting for hardware events.
* **Memory Alignment Safety:** Explicitly enforces `__attribute__((aligned(__alignof__(struct inotify_event))))` on the read buffer. Because `inotify_event` contains a flexible array member (`char name[]`), this prevents fatal Bus Errors/Segmentation Faults on strict-alignment architectures like ARM.
* **Signal Safety (EINTR):** Implements asynchronous-safe graceful shutdowns using volatile `sig_atomic_t` interrupts. Properly catches interrupted system calls (`EINTR`) during blocking reads to prevent violent crashes.
* **State Lifecycle Management:** Safely tracks filesystem events to prevent user-space array memory leaks. Relies strictly on kernel `IN_IGNORED` events to clean up Watch Descriptors (`wd`), avoiding Time-of-Check to Time-of-Use (TOCTOU) race conditions and double-delete `EINVAL` errors.
