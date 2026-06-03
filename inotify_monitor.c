/*
 * inotify_monitor.c
 *
 * Linux Filesystem Event Monitor using inotify kernel API
 *
 * inotify is a Linux kernel subsystem that provides
 * file system event notification. Applications can
 * monitor files and directories for changes without
 * polling - the kernel notifies us when something happens.
 *
 * How inotify works at the kernel level:
 * 1. inotify_init1() → kernel creates an inotify instance
 * Returns a file descriptor (like opening a file)
 * The fd represents our "watch list"
 *
 * 2. inotify_add_watch() → kernel adds a watch descriptor
 * Kernel starts monitoring the path
 * Returns a watch descriptor (wd) - integer ID
 *
 * 3. read(fd) → kernel writes events to the fd
 * Blocks until events occur
 * Returns one or more inotify_event structs
 *
 * 4. inotify_rm_watch() → kernel stops watching
 *
 * 5. close(fd) → kernel cleans up inotify instance
 *
 * This is the same mechanism used by:
 * - systemd (watching unit files)
 * - VS Code (file change detection)
 * - Dropbox (detecting modified files)
 * - Make/build systems (rebuild on change)
 */
#define _XOPEN_SOURCE 700
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <getopt.h>
#include <sys/stat.h>
#include <sys/types.h>
/*
 * sys/inotify.h - the inotify kernel API header
 * Defines: inotify_init1(), inotify_add_watch(),
 * inotify_rm_watch(), struct inotify_event,
 * IN_* event masks
 */

#include <sys/inotify.h>


/* === Constants === */

/*
 * Buffer size for reading inotify events
 *
 * inotify_event has a variable length - the name field
 * at the end can be 0 to NAME_MAX (255) bytes
 *
 * sizeof(struct inotify_event) + NAME_MAX + 1
 * = 16 + 255 + 1 = 272 bytes per event minimum
 *
 * We use 4096 (one page) to hold multiple events
 * The kernel may batch multiple events in one read()
 * for efficiency
 */

#define EVENT_BUF_SIZE 4096

/*
 * Maximum number of directories we can watch
 * Each watch uses a file descriptor slot
 * Default Linux limit is 8192 watches per inotify instance
 */

#define MAX_WATCHES 64
/*
 * Maximum path length
 * PATH_MAX is 4096 on Linux but we use smaller for simplicity
 */

#define MAX_PATH_LEN 512

/*
 * Maximum extension filter length
 * e.g., ".c", ".py", ".log"
 */

#define MAX_EXT_LEN 16

/* === EVENT MASK === */

/*
 * IN_ALL_EVENTS would watch everything
 * We select specific events we care about:
 *
 * IN_CREATE    - file or directory created in watched dir
 * IN_DELETE    - file or directory deleted from watched dir
 * IN_MODIFY    - file content modified (write occurred)
 * IN_MOVED_FROM - file renamed/moved FROM watched dir
 * IN_MOVED_TO   - file renamed/moved TO watched dir
 * IN_CLOSE_WRITE - file opened for writing then closed
 * more reliable than IN_MODIFY for editors
 * (editors write temp file then rename)
 * IN_ATTRIB    - file metadata changed (permissions, owner)
 * IN_DELETE_SELF - the watched file itself was deleted
 * IN_MOVE_SELF   - the watched file itself was moved
 */

#define WATCH_MASK (IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF)


/* === DATA STRUCTURES === */

/*
 * WatchEntry - tracks one watched directory
 *
 * We maintain a mapping of:
 * watch descriptor (wd) → directory path
 *
 * This is needed because inotify events only give us
 * the wd (integer) and filename - not the full path
 * We look up the directory path using the wd
 */

typedef struct {
    int wd; /* watch descriptor from inotify_add_watch */
    char path[MAX_PATH_LEN]; /* directory path being watched */
} WatchEntry;


/* Config - runtime configuration */

typedef struct {
    char ext_filter[MAX_EXT_LEN]; /* filter by extension, "" = all files */
    int recursive; /* watch subdirectories (not implemented) */
    int verbose; /* show all events including IN_ATTRIB */
    int log_to_file; /* write events to log file */
    FILE *log_file; /* log file handle */
} Config;

/* === GLOBAL STATE === */

/*
 * inotify file descriptor
 * Global so signal handler can close it cleanly
 */

static int inotify_fd = -1;

/* Watch entries array - maps wd to path */
static WatchEntry watches[MAX_WATCHES];
static int watch_count = 0;

/*
 * Running flag - set to 0 by signal handler
 * Explicitly using sig_atomic_t guarantees single-cycle memory 
 * writes, preventing memory corruption if Ctrl+C interrupts execution.
 */

static volatile sig_atomic_t running = 1;

/* Global config */
static Config config;

/* === SIGNAL HANDLING === */

/*
 * signal_handler - called when Ctrl+C (SIGINT) or kill (SIGTERM)
 *
 * IMPORTANT: signal handlers must be async-signal-safe
 * Cannot call: printf, malloc, mutex_lock
 * Can call: write(), _exit(), signal()
 * Setting a flag is the safest approach
 */

static void signal_handler(int signum)
{
    (void)signum; /* suppress unused parameter warning */
    running = 0; /* tell main loop to stop */
}


/* === UTILITY FUNCTIONS === */

/*
 * get_timestamp - formatted timestamp string
 * Uses localtime_r (reentrant version of localtime)
 * strftime formats like: 2024-01-15 14:30:45
 * buf must be at least 20 bytes
 */

static void get_timestamp(char *buf, size_t buf_size)
{
    time_t now = time(NULL);
    struct tm tm_info;

    localtime_r(&now, &tm_info);
    strftime(buf, buf_size, "%Y-%m-%d %H:%M:%S", &tm_info);
}

/*
 * get_extension - extract file extension from filename
 *
 * Returns pointer to extension including dot: ".c", ".py"
 * Returns "" if no extension found
 *
 * Example: "main.c" → ".c"
 *          "Makefile" → ""
 *          ".hidden" → ""
 */
static const char *get_extension(const char *filename)
{
    const char *dot = strrchr(filename, '.');

    /*
     * strrchr returns NULL if '.' not found
     * dot == filename means file starts with dot (.hidden)
     * We don't count those as having an extension
     */
    if (!dot || dot == filename)
    {
        return "";
    }
    return dot;
}

/*
 * should_report - decide if this event should be shown
 *
 * Applies extension filter if configured
 * Returns 1 if event should be reported, 0 if filtered
 */
static int should_report(const char *filename)
{
    /* No filter - report everything */
    if (config.ext_filter[0] == '\0')
    {
        return 1;
    }
    /* Get file extension and compare */
    const char *ext = get_extension(filename);
    return strcmp(ext, config.ext_filter) == 0;
}


/*
 * get_watch_path - look up directory path for a watch descriptor
 *
 * Returns path string or NULL if wd not found
 */
static const char *get_watch_path(int wd)
{
    for (int i = 0; i < watch_count; i++) {
        if (watches[i].wd == wd)
        {
            return watches[i].path;
        }
    }
    return NULL;
}

/*
 * event_mask_to_string - convert inotify event mask to human string
 *
 * inotify events are bitmasks - multiple flags can be set
 * We check each flag and build a description string
 *
 * The mask field in inotify_event can have:
 * - Event bits (what happened)
 * - Flag bits (extra info about the event)
 *
 * Important flags:
 * IN_ISDIR - the event happened on a directory not a file
 * IN_Q_OVERFLOW - event queue overflowed (we lost events)
 * IN_UNMOUNT - watched filesystem was unmounted
 * IN_IGNORED - watch was removed (auto or manual)
 */
static void event_mask_to_string(uint32_t mask, char *buf, size_t buf_size)
{
    buf[0] = '\0';

    /* check each event type */
    if (mask & IN_CREATE)      strncat(buf, "CREATE ",     buf_size - strlen(buf) - 1);
    if (mask & IN_DELETE)      strncat(buf, "DELETE ",     buf_size - strlen(buf) - 1);
    if (mask & IN_MODIFY)      strncat(buf, "MODIFY ",     buf_size - strlen(buf) - 1);
    if (mask & IN_MOVED_FROM)  strncat(buf, "MOVED_FROM ", buf_size - strlen(buf) - 1);
    if (mask & IN_MOVED_TO)    strncat(buf, "MOVED_TO ",   buf_size - strlen(buf) - 1);
    if (mask & IN_CLOSE_WRITE) strncat(buf, "CLOSE_WRITE ",buf_size - strlen(buf) - 1);
    if (mask & IN_ATTRIB)      strncat(buf, "ATTRIB ",     buf_size - strlen(buf) - 1);
    if (mask & IN_DELETE_SELF) strncat(buf, "DELETE_SELF ",buf_size - strlen(buf) - 1);
    if (mask & IN_MOVE_SELF)   strncat(buf, "MOVE_SELF ",  buf_size - strlen(buf) - 1);

    /* Check info flags */
    if (mask & IN_ISDIR)       strncat(buf, "[DIR] ",      buf_size - strlen(buf) - 1);
    if (mask & IN_Q_OVERFLOW)  strncat(buf, "[OVERFLOW] ", buf_size - strlen(buf) - 1);
    if (mask & IN_UNMOUNT)     strncat(buf, "[UNMOUNT] ",  buf_size - strlen(buf) - 1);

    /* Remove trailing space */
    size_t len = strlen(buf);
    if (len > 0 && buf[len-1] == ' ')
        buf[len-1] = '\0';
}

/* === CORE FUNCTIONS === */

/*
 * add_watch - start watching a directory
 *
 * Calls inotify_add_watch() kernel API
 * Stores the wd→path mapping in our watches array
 *
 * Returns: watch descriptor on success, -1 on failure
 *
 * Common failures:
 * ENOENT - path doesn't exist
 * EACCES - permission denied
 * ENOSPC - too many watches (kernel limit)
 * ENOMEM - kernel out of memory
 */

static int add_watch(const char *path)
{
    if (watch_count >= MAX_WATCHES) {
        fprintf(stderr, "Error: maximum watches (%d) reached\n", MAX_WATCHES);
        return -1;
    }
    
    /*
     * inotify_add_watch - add path to our inotify instance
     *
     * Arguments:
     * inotify_fd - our inotify instance (from inotify_init1)
     * path       - directory or file to watch
     * WATCH_MASK - which events to report
     *
     * Returns: watch descriptor (positive int) on success
     *          -1 on failure with errno set
     *
     * If path is already watched - updates the mask
     * and returns existing wd (idempotent)
     */
    int wd = inotify_add_watch(inotify_fd, path, WATCH_MASK);
    if (wd < 0) {
        fprintf(stderr, "Error watching '%s' : %s\n", path, strerror(errno));
        return -1;
    }

    /* Store the mapping */
    watches[watch_count].wd = wd;
    strncpy(watches[watch_count].path, path, MAX_PATH_LEN - 1);
    watches[watch_count].path[MAX_PATH_LEN - 1] = '\0';
    watch_count++;
    printf("Watching: %s (wd=%d)\n", path, wd);
    return wd;
}

/*
 * remove_watch - stop watching a directory
 *
 * Calls inotify_rm_watch() kernel API
 * Removes from our watches array
 */
static void remove_watch_from_array(int wd)
{
    /* Remove from our array by shifting */
    for (int i = 0; i < watch_count; i++) {
        if (watches[i].wd == wd) {
            /* Shift remaining entries left */
            memmove(&watches[i], &watches[i + 1], (watch_count - i - 1) * sizeof(WatchEntry));
            watch_count--;
            return;
        }
    }
}

/*
 * process_event - handle one inotify event
 *
 * Called for each event read from inotify_fd
 * Formats and prints the event information
 *
 * struct inotify_event layout:
 * {
 *   int      wd;      watch descriptor
 *   uint32_t mask;    event type bitmask
 *   uint32_t cookie;  links related events (rename pairs)
 *   uint32_t len;     length of name field (including padding)
 *   char     name[];  filename (variable length, NUL terminated)
 * }
 *
 * IMPORTANT: name field is only present if event is for
 * a file INSIDE a watched directory. If the watched item
 * itself generated the event (IN_DELETE_SELF etc) then
 * len=0 and name is absent.
 */
static void process_event(const struct inotify_event *event)
{
    char timestamp[32];
    char event_str[256];
    char full_path[MAX_PATH_LEN * 2];

    /*
     * This is the only safe place to clean up the local array, because 
     * it catches unmounts, deletions, and manual removals uniformly.
     */
    if (event->mask & IN_IGNORED) {
        remove_watch_from_array(event->wd);
        return;
    }

    /* Skip overflow events - just warn */
    if (event->mask & IN_Q_OVERFLOW) {
        fprintf(stderr, "Warning: inotify queue overflow "
                "— some events may have been lost\n");
        return;
    }

    /* Get the directory path for this watch descriptor */
    const char *dir_path = get_watch_path(event->wd);
    if (!dir_path)
        return;

    /*
     * Build the full path
     * event->len > 0 means there is a filename
     * event->name is the filename within the watched dir
     */
    if (event->len > 0) {
        /* Event on a file inside the watched directory */
        snprintf(full_path, sizeof(full_path),
                 "%s/%s", dir_path, event->name);

        /* Apply extension filter */

        if (!should_report(event->name))
            return;
        
        /* Skip IN_ATTRIB unless verbose mode */

        if ((event->mask & IN_ATTRIB) &&
            !(event->mask & ~IN_ATTRIB) &&
            !config.verbose)
            return;
    } else {
        /* Event on the watched directory itself */
        strncpy(full_path, dir_path, sizeof(full_path) - 1);
    }

    /* Format timestamp */
    get_timestamp(timestamp, sizeof(timestamp));
    /* Convert mask to readable string */
    event_mask_to_string(event->mask, event_str, sizeof(event_str));

    /*
     * Print the event
     * cookie links MOVED_FROM and MOVED_TO events for same rename
     * Useful to correlate "moved from X to Y"
     */

    if (event->mask & (IN_MOVED_FROM | IN_MOVED_TO)) {
        printf("[%s] %-20s %s (cookie=%u)\n",
               timestamp, event_str, full_path, event->cookie);
    } else {
        printf("[%s] %-20s %s\n",
               timestamp, event_str, full_path);
    }

    /* Write to log file if configured */

    if (config.log_to_file && config.log_file) {
        fprintf(config.log_file, "[%s] %s %s\n",
                timestamp, event_str, full_path);
        fflush(config.log_file);
    }

    /*
     * We just log the removal. We DO NOT call inotify_rm_watch() here, 
     * because the kernel already destroyed it internally and is about 
     * to send an IN_IGNORED event on the next cycle to trigger cleanup.
     */
    if (event->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
        printf("Note: watched path removed: %s\n", dir_path);
    }
}

/*
 * run_monitor - main event loop
 *
 * Reads events from inotify_fd in a loop
 * Processes each event until signal received
 *
 * The read() call blocks until:
 * 1. One or more events are available
 * 2. Signal interrupts the read (EINTR)
 * 3. Error occurs
 *
 * The kernel may batch multiple events in one read()
 * We iterate through all events in the buffer
 */

static void run_monitor(void)
{
    /*
     * Event buffer - must be aligned for struct inotify_event
     * We use a char array but cast to inotify_event*
     * The __attribute__((aligned)) ensures proper alignment
     */
    char buf[EVENT_BUF_SIZE]
        __attribute__((aligned(__alignof__(struct inotify_event))));

    printf("\nMonitoring started. Press Ctrl+C to stop.\n\n");

    while (running) {
        /*
         * read() blocks until events available
         * Returns number of bytes read
         * Can return multiple events in one call
         *
         * Returns -1 on error:
         * EINTR - interrupted by signal (our Ctrl+C)
         *         this is expected - just loop and check running
         * EAGAIN - no data (only if non-blocking)
         */
        ssize_t bytes_read = read(inotify_fd, buf, sizeof(buf));

        if (bytes_read < 0) {
            if (errno == EINTR) {
                /*
                 * Signal interrupted the read
                 * running flag already set to 0 by handler
                 * Loop condition will exit
                 */
                continue;
            }
            perror("read inotify");
            break;
        }

        if (bytes_read == 0) continue;

        /*
         * Process all events in the buffer
         *
         * We walk through the buffer manually because
         * each inotify_event has variable length (name field)
         * Cannot use a simple array index
         *
         * Pointer arithmetic:
         * p starts at buf
         * After each event: p += sizeof(event) + event->len
         * Stop when p reaches buf + bytes_read
         */

        char *p = buf;
        while (p < buf + bytes_read) {
            /* Cast current position to event pointer */
            const struct inotify_event *event =
                (const struct inotify_event *)p;

            process_event(event);
            /*
             * Advance pointer to next event
             * sizeof(*event) = 16 bytes (fixed header)
             * event->len = variable name field length
             *              includes NUL terminator and padding
             */
            p += sizeof(*event) + event->len;
        }
    }
}


/* === USAGE OPTIONS === */

static void print_usage(const char *prog)
{
    printf("Usage: %s [OPTIONS] <directory> [directory2 ...]\n\n",
           prog);
    printf("Options:\n");
    printf("  -e <ext>    Filter by extension (e.g., -e .c)\n");
    printf("  -l <file>   Log events to file\n");
    printf("  -v          Verbose (include attribute changes)\n");
    printf("  -h          Show this help\n\n");
    printf("Examples:\n");
    printf("  %s /home/user/projects\n", prog);
    printf("  %s -e .c /home/user/src\n", prog);
    printf("  %s -e .log -l events.log /var/log\n", prog);
    printf("  %s -v /etc\n\n", prog);
    printf("Events reported:\n");
    printf("  CREATE      — file or directory created\n");
    printf("  DELETE      — file or directory deleted\n");
    printf("  MODIFY      — file content changed\n");
    printf("  CLOSE_WRITE — file closed after writing\n");
    printf("  MOVED_FROM  — file moved away\n");
    printf("  MOVED_TO    — file moved here\n");
    printf("  ATTRIB      — metadata changed (verbose only)\n");
}

/* === MAIN === */

int main(int argc, char *argv[])
{
    int opt;
    int dirs_added = 0;


    /* Initialize config to defaults */
    memset(&config, 0, sizeof(config));

    /* === Parse command line arguments === */
    /*
     * getopt - standard Unix argument parser
     * "e:l:vh" means:
     * e: - takes argument (extension filter)
     * l: - takes argument (log file path)
     * v  - flag (verbose)
     * h  - flag (help)
     */
    while ((opt = getopt(argc, argv, "e:l:vh")) != -1) {
        switch (opt) {
        case 'e':
            strncpy(config.ext_filter, optarg, MAX_EXT_LEN - 1);
            printf("Filter: files with extension '%s'\n",
                   config.ext_filter);
            break;
        case 'l':
            config.log_file = fopen(optarg, "a");
            if (!config.log_file) {
                fprintf(stderr, "Cannot open log file '%s': %s\n",
                        optarg, strerror(errno));
                return 1;
            }
            config.log_to_file = 1;
            printf("Logging to: %s\n", optarg);
            break;
        case 'v':
            config.verbose = 1;
            printf("Verbose mode enabled\n");
            break;
        case 'h':
            print_usage(argv[0]);
            return 0;
        default:
            print_usage(argv[0]);
            return 1;
        }
    }
    /* Check at least one directory provided */

    if (optind >= argc) {
        fprintf(stderr, "Error: no directory specified\n\n");
        print_usage(argv[0]);
        if (config.log_file) fclose(config.log_file);  /* fix */
        return 1;
    }

    /* === Set up signal handling === */
    /*
     * Register handler for SIGINT (Ctrl+C) and SIGTERM (kill)
     * SA_RESTART - automatically restart interrupted syscalls
     *              except read() which we want interrupted
     * We use signal() for simplicity here
     * Production code would use sigaction()
     */

    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);

    /* === Create inotify instance === */
    /*
     * inotify_init1 - create inotify instance
     * Returns file descriptor or -1 on error
     *
     * IN_NONBLOCK - make fd non-blocking
     *               We don't use this - we want blocking read()
     * IN_CLOEXEC  - close fd on exec()
     *               Good practice - prevents fd leaks if we fork
     *
     * Passing 0 for flags = blocking mode, no close-on-exec
     * We pass IN_CLOEXEC as best practice
     */

    inotify_fd = inotify_init1(IN_CLOEXEC);
    if (inotify_fd < 0) {
        perror("inotify_init1");
        if (config.log_file) fclose(config.log_file);  /* fix */
        return 1;
    }

    /* === Add watches for each directory argument === */

    for (int i = optind; i < argc; i++) {
        /*
         * Verify path exists and is a directory
         * stat() fills struct stat with file metadata
         * S_ISDIR() macro checks if it's a directory
         */
        struct stat st;
        if (stat(argv[i], &st) < 0) {
            fprintf(stderr, "Cannot access '%s': %s\n",
                    argv[i], strerror(errno));
            continue;
        }
        if (!S_ISDIR(st.st_mode)) {
            fprintf(stderr, "Not a directory: '%s'\n", argv[i]);
            continue;
        }
        if (add_watch(argv[i]) >= 0)
            dirs_added++;
    }

    if (dirs_added == 0) {
        fprintf(stderr, "Error: no directories watched\n");
        close(inotify_fd);
        if (config.log_file) fclose(config.log_file);  /* fix */
        return 1;
    }

    /* === Run the event loop === */

    run_monitor();

    /* === Cleanup === */
    /*
     * close() on the inotify fd:
     * - Removes all watches automatically
     * - Frees kernel resources
     * - Any pending events are discarded
     */

    printf("\nStopping monitor...\n");
    close(inotify_fd);
    if (config.log_file) fclose(config.log_file);

    printf("Monitor stopped. Watched %d director%s.\n",
           dirs_added, dirs_added == 1 ? "y" : "ies");
    return 0;
}