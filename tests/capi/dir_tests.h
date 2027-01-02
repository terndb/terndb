/* The driver's tests of databases kept in a directory (docs/spec/c-api.md §4.2 to §4.4), included by
 * driver.c, whose harness they use. Each runs in memory mode and in disk mode unless it is about one
 * of them. A test that needs another process forks it while this one has no library thread: before its
 * first open, or after a close, which leaves none.
 */
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <mach/mach.h>
#include <sys/resource.h>
#include <sys/stat.h>

static const char *const MODES[] = {"memory", "disk"};
#define EACH_MODE(m) for (int m = 0; m < 2; m++)

/* ---- helpers ---------------------------------------------------------------------------------- */

static int drop_entry(const char *path, const struct stat *st, int kind, struct FTW *f) {
    (void)st, (void)kind, (void)f;
    return remove(path);
}

static void drop_dir(const char *path) { CHECK(nftw(path, drop_entry, 16, FTW_DEPTH | FTW_PHYS) == 0); }

/* A new empty directory, in `path`. */
static void new_dir(char path[256]) {
    const char *base = getenv("TMPDIR");
    snprintf(path, 256, "%s/terndb-capi-XXXXXX", base && *base ? base : "/tmp");
    CHECK(mkdtemp(path) != NULL);
}

static terndb_db *open_with(const char *path, terndb_config *cfg) {
    terndb_db *db = NULL;
    EXPECT_OK(terndb_open(path, strlen(path), cfg, &db, &err_));
    CHECK(db != NULL);
    return db;
}

static terndb_db *open_mode(const char *path, const char *mode) {
    terndb_config *cfg = config("mode", mode, NULL);
    terndb_db *db = open_with(path, cfg);
    terndb_config_free(cfg);
    return db;
}

/* A new database in `path` with table t and its three rows, left open; its session in `*c`. */
static terndb_db *made(const char *path, const char *mode, terndb_conn **c) {
    terndb_db *db = open_mode(path, mode);
    *c = session(db);
    RUN(*c, NULL, ENV_CREATE_T);
    RUN(*c, NULL, ENV_INSERT_T);
    return db;
}

static void close_ok(terndb_db *db) { EXPECT_OK(terndb_close(db, &err_)); }

/* The rows of t, whose ids are 1 to their number, or the test fails. */
static int64_t rows_of(terndb_db *db) {
    terndb_conn *c = session(db);
    terndb_result *r = run(c, NULL, ENV_SELECT_T, ENV_SELECT_T_LEN);
    terndb_batch *b = NULL;
    int64_t n = 0;
    int k;
    while ((k = terndb_result_next(r, &b, &(terndb_error *){NULL})) == 1) {
        const terndb_column *id = terndb_column_field(terndb_batch_root(b), 0);
        for (size_t i = 0; i < terndb_batch_rows(b); i++) CHECK(terndb_column_get_i64(id, i) == ++n);
        terndb_batch_free(b);
    }
    CHECK(k == 0);
    terndb_result_free(r);
    terndb_conn_close(c);
    return n;
}

/* Opens `path` in the mode it is kept in, counts t's rows, and closes it. */
static int64_t rows_in(const char *path) {
    terndb_db *db = open_with(path, NULL);
    int64_t n = rows_of(db);
    close_ok(db);
    return n;
}

#if TSAN
static void *nothing_main(void *arg) { return arg; }
#endif

/* The process's threads, one that has ended and was not joined among them. The kernel lists a joined
 * thread a moment longer; the thread library does not, so a listed one it does not know is not counted. */
static int threads_now(void) {
#if TSAN
    /* ThreadSanitizer starts a thread of its own beside the process's first and keeps it: it is there
     * before the first count, so no count includes it that another compared with it does not. */
    static int first = 1;
    pthread_t t;
    if (first) CHECK(pthread_create(&t, NULL, nothing_main, NULL) == 0 && pthread_join(t, NULL) == 0);
    first = 0;
#endif
    thread_act_array_t list;
    mach_msg_type_number_t n = 0;
    int known = 0;
    CHECK(task_threads(mach_task_self(), &list, &n) == KERN_SUCCESS);
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        if (pthread_from_mach_thread_np(list[i]) != NULL) known++;
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
    return known;
}

static int fds_now(void) {
    int n = 0;
    for (int fd = 0; fd < 1024; fd++)
        if (fcntl(fd, F_GETFD) != -1) n++;
    return n;
}

/* The octets of CONTROL, and how many entries the directory has: what a refused open must leave. */
struct seen { uint8_t control[16384]; ssize_t len; int entries; };

static struct seen look(const char *path) {
    struct seen s;
    memset(&s, 0, sizeof s);
    char file[300];
    snprintf(file, sizeof file, "%s/CONTROL", path);
    int fd = open(file, O_RDONLY);
    s.len = fd < 0 ? -1 : read(fd, s.control, sizeof s.control);
    if (fd >= 0) close(fd);
    DIR *d = opendir(path);
    if (d != NULL) {
        while (readdir(d) != NULL) s.entries++;
        closedir(d);
    }
    return s;
}

static int same_dir(const char *path, const struct seen *before) {
    struct seen now = look(path);
    return now.len == before->len && now.entries == before->entries && memcmp(now.control, before->control, sizeof now.control) == 0;
}

/* The value of detail `key` of `e`'s first entry, in `out`; "" when it has none. */
static void detail_of(terndb_error *e, const char *key, char out[300]) {
    out[0] = 0;
    for (size_t i = 0; i < terndb_error_detail_count(e, 0); i++) {
        const char *k, *v;
        size_t kl, vl;
        terndb_error_detail(e, 0, i, &k, &kl, &v, &vl);
        if (kl == strlen(key) && memcmp(k, key, kl) == 0) snprintf(out, 300, "%.*s", (int)vl, v);
    }
}

/* The open of `path` with `cfg` (freed here) is refused with `code`, its detail `key` being `want` when
 * `key` is given; the handle stays NULL, no thread is left, and the directory is as it was. */
static void refused(const char *path, terndb_config *cfg, const char *code, const char *key, const char *want) {
    struct seen before = look(path);
    int threads = threads_now(), fds = fds_now();
    terndb_db *db = NULL;
    terndb_error *e = NULL;
    int rc = terndb_open(path, strlen(path), cfg, &db, &e);
    char got[300] = "";
    if (e != NULL && key != NULL) detail_of(e, key, got);
    if (rc != -1 || strcmp(code_of(e), code) != 0 || (key != NULL && strcmp(got, want) != 0)) {
        fprintf(stderr, "open of %s: expected %s %s, got %d %s %s\n", path, code, want ? want : "", rc, code_of(e), got);
        exit(1);
    }
    terndb_error_free(e);
    CHECK(db == NULL);
    CHECK(threads_now() == threads);
    CHECK(fds_now() == fds);
    CHECK(same_dir(path, &before));
    terndb_config_free(cfg);
}

/* ---- open, close and open again --------------------------------------------------------------- */

static void test_dir_roundtrip(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        CHECK(terndb_db_is_memory(db) == (m == 0));
        terndb_conn_close(c);
        close_ok(db);
        /* Named again, and left to the directory. */
        db = open_mode(path, MODES[m]);
        CHECK(rows_of(db) == 3);
        c = session(db);
        RUN(c, NULL, ENV_INSERT_4);
        terndb_conn_close(c);
        close_ok(db);
        db = open_with(path, NULL);
        CHECK(terndb_db_is_memory(db) == (m == 0));
        CHECK(rows_of(db) == 4);
        close_ok(db);
        /* Opened and closed with nothing done. */
        for (int i = 0; i < 3; i++) close_ok(open_with(path, NULL));
        CHECK(rows_in(path) == 4);
        drop_dir(path);
    }
}

/* `memory_limit` is taken in both modes, and is the open's and not the directory's. */
static void test_dir_memory_limit(void) {
    init();
    EACH_MODE(m) {
        static const char *const limits[] = {"1", "1048576", "268435456", "0"};
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        for (size_t i = 0; i < sizeof limits / sizeof *limits; i++) {
            terndb_config *cfg = config("mode", MODES[m], "memory_limit", limits[i], NULL);
            db = open_with(path, cfg);
            terndb_config_free(cfg);
            CHECK(rows_of(db) == (i == 0 ? 3 : 4));
            if (i == 0) {
                c = session(db);
                RUN(c, NULL, ENV_INSERT_4);
                terndb_conn_close(c);
            }
            close_ok(db);
        }
        CHECK(rows_in(path) == 4);
        drop_dir(path);
    }
}

static void test_dir_default_mode(void) {
    init();
    char path[256], sub[300];
    new_dir(path);
    snprintf(sub, sizeof sub, "%s/db", path);
    terndb_db *db = open_with(sub, NULL); /* missing, so it is made, on disk */
    CHECK(!terndb_db_is_memory(db));
    close_ok(db);
    db = open_mode(sub, "memory");
    CHECK(terndb_db_is_memory(db));
    close_ok(db);
    db = open_with(sub, NULL); /* found in memory mode now */
    CHECK(terndb_db_is_memory(db));
    close_ok(db);
    drop_dir(path);
}

/* A memory-mode setting and no mode: refused by its key for a database that would be made, which would be
 * on disk, and taken by one found in memory mode. */
static void test_dir_default_mode_settings(void) {
    init();
    char path[256], sub[300];
    new_dir(path);
    snprintf(sub, sizeof sub, "%s/db", path);
    const char *dirs[2] = {path, sub};
    for (int i = 0; i < 2; i++) {
        refused(dirs[i], config("durability", "log", NULL), "C1002", "key", "durability");
        refused(dirs[i], config("durability", "snapshot", "snapshot_interval_ms", "5", NULL), "C1002", "key", "durability");
        refused(dirs[i], config("snapshot_interval_ms", "0", NULL), "C1002", "key", "snapshot_interval_ms");
        refused(dirs[i], config("create", "never", "durability", "log", NULL), "D4002", NULL, NULL);
    }
    CHECK(access(sub, F_OK) != 0);
    close_ok(open_mode(sub, "memory"));
    terndb_config *cfg = config("durability", "snapshot", "snapshot_interval_ms", "5", NULL);
    terndb_db *db = open_with(sub, cfg);
    terndb_config_free(cfg);
    CHECK(terndb_db_is_memory(db));
    close_ok(db);
    drop_dir(path);
}

static void test_dir_create(void) {
    init();
    EACH_MODE(m) {
        char path[256], sub[300];
        new_dir(path);
        snprintf(sub, sizeof sub, "%s/db", path);
        refused(sub, config("mode", MODES[m], "create", "never", NULL), "D4002", NULL, NULL);
        CHECK(access(sub, F_OK) != 0);
        refused(path, config("mode", MODES[m], "create", "never", NULL), "D4002", NULL, NULL);
        terndb_config *always = config("mode", MODES[m], "create", "always", NULL);
        close_ok(open_with(sub, always));
        terndb_config_free(always);
        refused(sub, config("mode", MODES[m], "create", "always", NULL), "D4003", NULL, NULL);
        terndb_config *never = config("create", "never", NULL);
        close_ok(open_with(sub, never));
        terndb_config_free(never);
        drop_dir(path);
    }
}

static void test_dir_relative_path(void) {
    init();
    EACH_MODE(m) {
        char path[256], sub[300];
        new_dir(path);
        snprintf(sub, sizeof sub, "%s/db", path);
        CHECK(chdir(path) == 0);
        terndb_conn *c;
        terndb_db *db = made("db", MODES[m], &c);
        /* The host goes elsewhere: the database stays where it was opened. */
        CHECK(chdir("/") == 0);
        RUN(c, NULL, ENV_INSERT_4);
        terndb_conn_close(c);
        close_ok(db);
        CHECK(rows_in(sub) == 4);
        drop_dir(path);
    }
}

static void test_dir_paths_refused(void) {
    init();
    char path[256], file[300];
    new_dir(path);
    terndb_db *db = NULL;
    EXPECT_CODE("C1002", terndb_open("/tmp/\xff\xfe", 7, NULL, &db, &err_));
    EXPECT_CODE("C1002", terndb_open(NULL, 4, NULL, &db, &err_));
    /* A zero octet ends no path short: the open fails and "/tmp/a" is not made. */
    snprintf(file, sizeof file, "%s/a", path);
    size_t n = strlen(file);
    memcpy(file + n + 1, "b", 2);
    EXPECT_CODE("D4004", terndb_open(file, n + 2, NULL, &db, &err_));
    CHECK(access(file, F_OK) != 0);
    /* A file, and a directory whose parent is missing. */
    int fd = open(file, O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0);
    close(fd);
    refused(file, NULL, "D4004", "errno", "20");
    snprintf(file, sizeof file, "%s/no/db", path);
    refused(file, NULL, "D4004", "errno", "2");
    /* A directory that may not be written. */
    CHECK(chmod(path, 0500) == 0);
    refused(path, NULL, "D4004", "errno", "13");
    CHECK(chmod(path, 0700) == 0);
    CHECK(db == NULL);
    drop_dir(path);
}

static void test_dir_settings_refused(void) {
    init();
    char path[256];
    new_dir(path);
    /* Refused before the directory is looked at: nothing is made in it. */
    refused(path, config("mode", "disk", "durability", "log", NULL), "C1002", "key", "durability");
    refused(path, config("mode", "disk", "snapshot_interval_ms", "5", NULL), "C1002", "key", "snapshot_interval_ms");
    refused(path, config("durability", "none", NULL), "C1007", "reason", "durability_none");
    refused(path, config("durability", "none", "snapshot_interval_ms", "5", NULL), "C1002", "key", "snapshot_interval_ms");
    refused(path, config("user", "x", NULL), "C1002", "key", "user");
    CHECK(look(path).len == -1);
    /* A directory found on disk refuses them alike, and a memory-mode one takes them. */
    close_ok(open_mode(path, "disk"));
    refused(path, config("durability", "log", NULL), "C1002", "key", "durability");
    refused(path, config("snapshot_interval_ms", "0", NULL), "C1002", "key", "snapshot_interval_ms");
    drop_dir(path);
    new_dir(path);
    terndb_config *all = config("mode", "memory", "durability", "snapshot", "snapshot_interval_ms", "0", "threads", "2",
                                "memory_limit", "1000000000", "max_snapshot_age_ms", "5", NULL);
    close_ok(open_with(path, all));
    terndb_config_free(all);
    drop_dir(path);
}

/* There and back, a row written in each mode, and each time found by an open that names none. */
static void test_dir_mode_change(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        for (int i = 1; i <= 4; i++) {
            const char *mode = MODES[(m + i) % 2];
            db = open_mode(path, mode);
            CHECK(terndb_db_is_memory(db) == (strcmp(mode, "memory") == 0));
            CHECK(rows_of(db) == 2 + i);
            c = session(db);
            RUN(c, NULL, ENV_NEXT_T);
            terndb_conn_close(c);
            close_ok(db);
            db = open_with(path, NULL);
            CHECK(terndb_db_is_memory(db) == (strcmp(mode, "memory") == 0));
            CHECK(rows_of(db) == 3 + i);
            close_ok(db);
        }
        drop_dir(path);
    }
}

/* The settings are those of the mode asked for, and a refused open changes no mode. */
static void test_dir_mode_change_settings(void) {
    init();
    char path[256];
    new_dir(path);
    close_ok(open_mode(path, "disk"));
    terndb_config *cfg = config("mode", "memory", "durability", "snapshot", "snapshot_interval_ms", "0", NULL);
    terndb_db *db = open_with(path, cfg);
    terndb_config_free(cfg);
    CHECK(terndb_db_is_memory(db));
    /* Locked, for an open in either mode. */
    EACH_MODE(m) {
        cfg = config("mode", MODES[m], NULL);
        EXPECT_CODE("D4001", terndb_open(path, strlen(path), cfg, &(terndb_db *){NULL}, &err_));
        terndb_config_free(cfg);
    }
    close_ok(db);
    refused(path, config("mode", "disk", "durability", "log", NULL), "C1002", "key", "durability");
    refused(path, config("mode", "disk", "create", "always", NULL), "D4003", NULL, NULL);
    db = open_with(path, NULL);
    CHECK(terndb_db_is_memory(db));
    close_ok(db);
    drop_dir(path);
}

/* A directory that takes no new file cannot go to disk, and is in memory mode still. */
static void test_dir_mode_change_unwritable(void) {
    init();
    char path[256];
    new_dir(path);
    terndb_conn *c;
    terndb_db *db = made(path, "memory", &c);
    terndb_conn_close(c);
    close_ok(db);
    CHECK(chmod(path, 0500) == 0);
    terndb_config *cfg = config("mode", "disk", NULL);
    EXPECT_CODE("D4004", terndb_open(path, strlen(path), cfg, &(terndb_db *){NULL}, &err_));
    terndb_config_free(cfg);
    CHECK(chmod(path, 0700) == 0);
    db = open_with(path, NULL);
    CHECK(terndb_db_is_memory(db) && rows_of(db) == 3);
    close_ok(db);
    drop_dir(path);
}

static void test_dir_damaged_control(void) {
    init();
    EACH_MODE(m) {
        char path[256], file[300];
        new_dir(path);
        close_ok(open_mode(path, MODES[m]));
        snprintf(file, sizeof file, "%s/CONTROL", path);
        struct stat st;
        CHECK(stat(file, &st) == 0);
        int fd = open(file, O_RDWR);
        for (off_t at = 100; at < st.st_size; at += 512) CHECK(pwrite(fd, "damage", 6, at) == 6);
        close(fd);
        refused(path, NULL, "D1001", NULL, NULL);
        refused(path, NULL, "D1001", NULL, NULL);
        refused(path, config("create", "always", NULL), "D4003", NULL, NULL);
        /* A file of something else, and one cut short. */
        CHECK(truncate(file, 10) == 0);
        refused(path, NULL, "D1001", NULL, NULL);
        drop_dir(path);
        /* An empty one is a creation that did not finish: nothing under `never`, made otherwise. */
        new_dir(path);
        snprintf(file, sizeof file, "%s/CONTROL", path);
        fd = open(file, O_CREAT | O_WRONLY, 0600);
        close(fd);
        refused(path, config("create", "never", NULL), "D4002", NULL, NULL);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        CHECK(rows_in(path) == 3);
        drop_dir(path);
    }
}

static void test_dir_read_only(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        terndb_config *ro = config("read_only", "true", NULL);
        db = open_with(path, ro);
        terndb_config_free(ro);
        CHECK(rows_of(db) == 3);
        c = session(db);
        terndb_result *r = NULL;
        terndb_error *e = NULL;
        int rc = terndb_execute(c, NULL, NULL, NULL, ENV_INSERT_4, ENV_INSERT_4_LEN, NULL, 0, &r, &e);
        if (rc == 0) rc = terndb_result_next(r, &(terndb_batch *){NULL}, &e);
        CHECK(rc == -1 && strcmp(code_of(e), "T4001") == 0);
        close_ok(db);
        CHECK(rows_in(path) == 3);
        drop_dir(path);
    }
}

/* ---- the lock --------------------------------------------------------------------------------- */

static void test_lock_in_process(void) {
    init();
    EACH_MODE(m) {
        char path[256], alias[300];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        refused(path, NULL, "D4001", NULL, NULL);
        refused(path, config("mode", MODES[1 - m], NULL), "D4001", NULL, NULL);
        refused(path, config("read_only", "true", NULL), "D4001", NULL, NULL);
        snprintf(alias, sizeof alias, "%s/.", path); /* by another name */
        refused(alias, NULL, "D4001", NULL, NULL);
        /* The first is not disturbed. */
        RUN(c, NULL, ENV_INSERT_4);
        CHECK(rows_of(db) == 4);
        terndb_conn_close(c);
        close_ok(db);
        CHECK(rows_in(path) == 4);
        drop_dir(path);
    }
}

/* A child that holds `path` open in `mode` until it is told, by a byte, to end: closing it or not. */
static pid_t holder(const char *path, const char *mode, int *ready, int *tell, int closes) {
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        init();
        terndb_conn *c;
        terndb_db *db = made(path, mode, &c);
        CHECK(write(up[1], "r", 1) == 1);
        char b;
        CHECK(read(down[0], &b, 1) == 1);
        if (closes) close_ok(db);
        _exit(0);
    }
    close(up[1]);
    close(down[0]);
    *ready = up[0];
    *tell = down[1];
    return pid;
}

static void end_well(pid_t pid) {
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_lock_child_process(void) {
    EACH_MODE(m) {
        for (int closes = 0; closes < 2; closes++) {
            char path[256], b;
            new_dir(path);
            int ready, tell;
            pid_t pid = holder(path, MODES[m], &ready, &tell, closes);
            CHECK(read(ready, &b, 1) == 1);
            init();
            refused(path, NULL, "D4001", NULL, NULL);
            CHECK(write(tell, "e", 1) == 1);
            end_well(pid);
            /* Closed, or ended without closing: open either way, with every acknowledged row. */
            CHECK(rows_in(path) == 3);
            close(ready);
            close(tell);
            drop_dir(path);
        }
    }
}

/* A child forked while a database is open shares its open files: the close still unlocks it. */
static void test_lock_not_kept_by_a_fork(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        pid_t pid = fork();
        if (pid == 0) {
            pause();
            _exit(0);
        }
        terndb_conn_close(c);
        close_ok(db);
        CHECK(rows_in(path) == 3);
        kill(pid, SIGKILL);
        CHECK(waitpid(pid, NULL, 0) == pid);
        drop_dir(path);
    }
}

/* ---- the asynchronous open -------------------------------------------------------------------- */

static void test_dir_open_async(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_queue *q = NULL;
        EXPECT_OK(terndb_queue_new(&q, &err_));
        terndb_config *cfg = config("mode", MODES[m], NULL);
        char mine[256];
        snprintf(mine, sizeof mine, "%s", path);
        terndb_op *op = terndb_open_async(mine, strlen(mine), cfg, q, 7);
        memset(mine, 'x', sizeof mine); /* inputs are copied (§1 rule 6) */
        terndb_config_free(cfg);
        uint64_t tags[2];
        CHECK(terndb_queue_wait(q, tags, 2, 30000 * SLOWER) == 1 && tags[0] == 7);
        CHECK(terndb_op_poll(op) == 1);
        EXPECT_OK(terndb_op_error(op, &err_));
        terndb_db *db = terndb_op_take_db(op);
        CHECK(db != NULL && terndb_op_take_db(op) == NULL);
        terndb_op_free(op); /* the database is the caller's now */
        CHECK(terndb_db_is_memory(db) == (m == 0));
        terndb_conn *c = session(db);
        RUN(c, NULL, ENV_CREATE_T);
        RUN(c, NULL, ENV_INSERT_T);
        terndb_conn_close(c);
        /* A second open at the same time: refused through its operation. */
        op = await(terndb_open_async(path, strlen(path), NULL, q, 8));
        EXPECT_CODE("D4001", terndb_op_error(op, &err_));
        CHECK(terndb_op_take_db(op) == NULL);
        terndb_op_free(op);
        /* The close, asynchronously: durable and unlocked once it completes. */
        op = terndb_close_async(db, q, 9);
        CHECK(terndb_op_wait(op, -1) == 1);
        EXPECT_OK(terndb_op_error(op, &err_));
        terndb_op_free(op);
        CHECK(terndb_queue_drain(q, tags, 2) == 2 && tags[0] == 8 && tags[1] == 9);
        CHECK(rows_in(path) == 3);
        terndb_queue_free(q);
        drop_dir(path);
    }
}

static void test_dir_open_async_race(void) {
    init();
    char path[256];
    new_dir(path);
    for (int round = 0; round < 5; round++) {
        terndb_op *ops[4];
        int won = 0;
        for (int i = 0; i < 4; i++) ops[i] = terndb_open_async(path, strlen(path), NULL, NULL, 0);
        terndb_db *db = NULL;
        for (int i = 0; i < 4; i++) {
            await(ops[i]);
            terndb_error *e = NULL;
            if (terndb_op_error(ops[i], &e) == 0) {
                won++;
                db = terndb_op_take_db(ops[i]);
            } else {
                CHECK(strcmp(code_of(e), "D4001") == 0);
                terndb_error_free(e);
            }
            terndb_op_free(ops[i]);
        }
        CHECK(won == 1 && db != NULL);
        close_ok(db);
    }
    drop_dir(path);
}

static void test_dir_open_cancelled(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        int threads = threads_now(), fds = fds_now();
        for (int i = 0; i < 20; i++) {
            terndb_op *op = terndb_open_async(path, strlen(path), NULL, NULL, 0);
            usleep((useconds_t)(i * 150));
            terndb_op_cancel(op);
            CHECK(terndb_op_wait(op, 30000 * SLOWER) == 1);
            terndb_error *e = NULL;
            int rc = terndb_op_error(op, &e);
            db = terndb_op_take_db(op);
            if (rc == 0) {
                CHECK(db != NULL); /* it had opened first */
                close_ok(db);
            } else {
                CHECK(strcmp(code_of(e), "T1007") == 0 && db == NULL);
                terndb_error_free(e);
            }
            terndb_op_cancel(op); /* once complete: nothing */
            terndb_op_free(op);
            CHECK(threads_now() == threads);
            CHECK(fds_now() == fds);
        }
        CHECK(rows_in(path) == 3);
        drop_dir(path);
    }
}

static void test_dir_open_freed(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        int threads = threads_now();
        terndb_queue *q = NULL;
        EXPECT_OK(terndb_queue_new(&q, &err_));
        for (int i = 0; i < 20; i++) {
            /* Freed pending, or complete with its database not taken: closed and unlocked either way. */
            terndb_op *op = terndb_open_async(path, strlen(path), NULL, q, 5);
            usleep((useconds_t)(i * 150));
            terndb_op_free(op);
            CHECK(threads_now() == threads);
            CHECK(rows_in(path) == 3);
        }
        terndb_queue_free(q);
        /* Its queue freed first: the open still completes and yields its database. */
        for (int i = 0; i < 5; i++) {
            EXPECT_OK(terndb_queue_new(&q, &err_));
            terndb_op *op = terndb_open_async(path, strlen(path), NULL, q, 6);
            terndb_queue_free(q);
            await(op);
            EXPECT_OK(terndb_op_error(op, &err_));
            db = terndb_op_take_db(op);
            terndb_op_free(op);
            CHECK(rows_of(db) == 3);
            close_ok(db);
        }
        /* A failed one freed, and one freed without a wait. */
        for (int i = 0; i < 2; i++) {
            terndb_config *never = config("create", "always", NULL);
            terndb_op *op = terndb_open_async(path, strlen(path), never, NULL, 0);
            terndb_config_free(never);
            if (i == 0) await(op);
            terndb_op_free(op);
            CHECK(threads_now() == threads);
        }
        CHECK(rows_in(path) == 3);
        drop_dir(path);
    }
}

/* ---- the close -------------------------------------------------------------------------------- */

static void test_dir_close_with_handles_open(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        RUN(c, NULL, ENV_CREATE_BIG);
        RUN(c, NULL, ENV_INSERT_BIG_A);
        terndb_txn *t = NULL;
        EXPECT_OK(terndb_begin(c, NULL, &t, &err_));
        RUN(c, t, ENV_INSERT_4); /* never committed */
        terndb_stmt *s = NULL;
        EXPECT_OK(terndb_prepare(c, ENV_SELECT_T, ENV_SELECT_T_LEN, &s, &err_));
        terndb_exec_options *eo = NULL;
        EXPECT_OK(terndb_exec_options_new(&eo, &err_));
        EXPECT_OK(terndb_exec_options_set_prefetch_bytes(eo, 2048, &err_));
        terndb_conn *c2 = session(db);
        terndb_result *r = NULL;
        EXPECT_OK(terndb_execute(c2, NULL, NULL, eo, ENV_CROSS_BIG, ENV_CROSS_BIG_LEN, NULL, 0, &r, &err_));
        terndb_batch *b = NULL;
        CHECK(terndb_result_next(r, &b, &(terndb_error *){NULL}) == 1);
        terndb_op *ops[8];
        for (int i = 0; i < 8; i++) ops[i] = terndb_execute_async(c2, NULL, NULL, NULL, ENV_COUNT_T, ENV_COUNT_T_LEN, NULL, 0, NULL, 0);
        int threads = threads_now();
        close_ok(db);
        CHECK(threads_now() == threads - 1);
        for (int i = 0; i < 8; i++) {
            CHECK(terndb_op_wait(ops[i], 5000 * SLOWER) == 1);
            terndb_error *e = NULL;
            if (terndb_op_error(ops[i], &e) != 0) CHECK(strcmp(code_of(e), "T1007") == 0);
            terndb_error_free(e);
            terndb_op_free(ops[i]);
        }
        EXPECT_CODE("C1006", terndb_commit(t, NULL, &err_));
        CHECK(terndb_batch_rows(b) > 0);
        /* The directory is the next open's while the old handles live, and after they are freed. */
        db = open_with(path, NULL);
        CHECK(rows_of(db) == 3);
        terndb_batch_free(b);
        terndb_result_free(r);
        terndb_stmt_free(s);
        terndb_txn_free(t);
        terndb_conn_close(c);
        terndb_conn_close(c2);
        terndb_exec_options_free(eo);
        CHECK(rows_of(db) == 3);
        close_ok(db);
        drop_dir(path);
    }
}

/* Writes past `octets` into any file fail from here on, as on a full disk; RLIM_INFINITY lifts it. */
static void limit_files(rlim_t octets) {
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit l;
    CHECK(getrlimit(RLIMIT_FSIZE, &l) == 0);
    l.rlim_cur = octets == RLIM_INFINITY ? l.rlim_max : octets;
    CHECK(setrlimit(RLIMIT_FSIZE, &l) == 0);
}

/* The code `env` ends with in a transaction of its own: "" when it succeeds. */
static void ends_with(terndb_conn *c, const uint8_t *env, size_t len, char code[8]) {
    terndb_result *r = NULL;
    terndb_batch *b = NULL;
    terndb_error *e = NULL;
    int rc = terndb_execute(c, NULL, NULL, NULL, env, len, NULL, 0, &r, &e);
    if (rc == 0) {
        while ((rc = terndb_result_next(r, &b, &e)) == 1) terndb_batch_free(b);
        terndb_result_free(r);
    }
    snprintf(code, 8, "%s", code_of(e));
    terndb_error_free(e);
}

/* The database has stopped being served (§4.3 rule 5), and says why until it is closed. */
static void stopped(terndb_db *db, terndb_conn *c) {
    terndb_conn *c2 = NULL;
    EXPECT_CODE("D4004", terndb_session(db, NULL, &c2, &err_));
    CHECK(c2 == NULL);
    terndb_txn *t = NULL;
    EXPECT_CODE("C1006", terndb_begin(c, NULL, &t, &err_));
    terndb_conn_close(c);
    int threads = threads_now();
    EXPECT_CODE("D4004", terndb_close(db, &err_));
    CHECK(threads_now() == threads - 1);
}

static void test_implicit_commit_fails(void) {
    init();
    EACH_MODE(m) {
        char path[256], code[8];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        limit_files(4096);
        ends_with(c, ENV_INSERT_4, ENV_INSERT_4_LEN, code);
        if (strcmp(code, "T2001") != 0) fprintf(stderr, "the commit ended with '%s'\n", code);
        CHECK(strcmp(code, "T2001") == 0);
        /* The directory is let go as the database stops, before the host closes its handle. */
        limit_files(RLIM_INFINITY);
        terndb_db *next = open_with(path, NULL);
        CHECK(rows_of(next) == 3);
        stopped(db, c);
        c = session(next);
        RUN(c, NULL, ENV_INSERT_4);
        terndb_conn_close(c);
        close_ok(next);
        CHECK(rows_in(path) == 4);
        drop_dir(path);
    }
}

static void test_dir_close_fails(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        int threads = threads_now();
        limit_files(4096);
        EXPECT_CODE("D4004", terndb_close(db, &err_));
        limit_files(RLIM_INFINITY);
        CHECK(threads_now() == threads - 1);
        EXPECT_CODE("C1006", terndb_begin(c, NULL, &(terndb_txn *){NULL}, &err_));
        terndb_conn_close(c);
        CHECK(rows_in(path) == 3); /* every commit was in the log */
        /* The same through the asynchronous form. */
        db = open_with(path, NULL);
        c = session(db);
        RUN(c, NULL, ENV_INSERT_4);
        terndb_conn_close(c);
        limit_files(4096);
        terndb_op *op = await(terndb_close_async(db, NULL, 0));
        limit_files(RLIM_INFINITY);
        EXPECT_CODE("D4004", terndb_op_error(op, &err_));
        terndb_op_free(op);
        CHECK(rows_in(path) == 4);
        drop_dir(path);
    }
}

/* ---- snapshots -------------------------------------------------------------------------------- */

static void test_dir_snapshot(void) {
    init();
    char path[256];
    new_dir(path);
    terndb_conn *c;
    terndb_db *db = made(path, "memory", &c);
    EXPECT_OK(terndb_snapshot(db, "", 0, &err_));
    EXPECT_OK(terndb_snapshot(db, NULL, 0, &err_));
    /* With a transaction open, whose row is in the image and not in the database. */
    terndb_txn *t = NULL;
    EXPECT_OK(terndb_begin(c, NULL, &t, &err_));
    RUN(c, t, ENV_INSERT_4);
    terndb_queue *q = NULL;
    EXPECT_OK(terndb_queue_new(&q, &err_));
    terndb_op *ops[4];
    for (int i = 0; i < 4; i++) ops[i] = terndb_snapshot_async(db, "", 0, q, (uint64_t)i);
    terndb_op_free(terndb_snapshot_async(db, "", 0, NULL, 0)); /* freed pending */
    for (int i = 0; i < 4; i++) {
        await(ops[i]);
        EXPECT_OK(terndb_op_error(ops[i], &err_));
        terndb_op_cancel(ops[i]); /* once complete: nothing */
        terndb_op_free(ops[i]);
    }
    uint64_t tags[8];
    CHECK(terndb_queue_drain(q, tags, 8) == 4);
    EXPECT_OK(terndb_rollback(t, &err_));
    terndb_txn_free(t);
    EXPECT_CODE("C1007", terndb_snapshot(db, "/tmp/x", 6, &err_));
    terndb_conn_close(c);
    close_ok(db);
    EXPECT_CODE("C1002", terndb_snapshot(NULL, "", 0, &err_));
    CHECK(rows_in(path) == 3);
    terndb_queue_free(q);
    drop_dir(path);
}

static void test_dir_snapshot_fails(void) {
    init();
    char path[256];
    new_dir(path);
    terndb_config *cfg = config("mode", "memory", "durability", "snapshot", NULL);
    terndb_db *db = open_with(path, cfg);
    terndb_conn *c = session(db);
    RUN(c, NULL, ENV_CREATE_T);
    RUN(c, NULL, ENV_INSERT_T);
    EXPECT_OK(terndb_snapshot(db, "", 0, &err_));
    RUN(c, NULL, ENV_INSERT_4);
    limit_files(4096);
    EXPECT_CODE("D4004", terndb_snapshot(db, "", 0, &err_));
    limit_files(RLIM_INFINITY);
    EXPECT_CODE("D4004", terndb_snapshot(db, "", 0, &err_));
    stopped(db, c);
    CHECK(rows_in(path) == 3); /* the last snapshot */
    terndb_config_free(cfg);
    drop_dir(path);
}

static void test_unsupported_calls(void) {
    init();
    char path[256];
    new_dir(path);
    terndb_db *dbs[2] = {open_db(), open_mode(path, "disk")};
    for (int i = 0; i < 2; i++) {
        terndb_db *db = dbs[i], *out = NULL;
        struct { terndb_op *op; const char *code, *reason; } calls[] = {
            {terndb_snapshot_async(db, "", 0, NULL, 0), i == 0 ? "C1002" : "C1007", i == 0 ? "" : "disk_mode"},
            {terndb_snapshot_async(db, "snapdir", 7, NULL, 0), "C1007", i == 0 ? "snapshot_to" : "disk_mode"},
            {terndb_clone_async(db, "", 0, NULL, NULL, 0), "C1007", "clone"},
            {terndb_promote_async(db, "promoted", 8, NULL, NULL, 0), "C1007", "promote"},
        };
        for (size_t k = 0; k < sizeof calls / sizeof *calls; k++) {
            await(calls[k].op);
            terndb_error *e = NULL;
            char got[300];
            CHECK(terndb_op_error(calls[k].op, &e) == -1);
            detail_of(e, "reason", got);
            CHECK(strcmp(code_of(e), calls[k].code) == 0 && strcmp(got, calls[k].reason) == 0);
            terndb_error_free(e);
            if (k > 1) CHECK(terndb_op_take_db(calls[k].op) == NULL); /* a snapshot yields no database */
            terndb_op_free(calls[k].op);
        }
        EXPECT_CODE("C1007", terndb_snapshot(db, "snapdir", 7, &err_));
        EXPECT_CODE("C1007", terndb_clone(db, "", 0, NULL, &out, &err_));
        EXPECT_CODE("C1007", terndb_promote(db, "promoted", 8, NULL, &out, &err_));
        terndb_config *bad = config("user", "x", NULL);
        EXPECT_CODE("C1002", terndb_clone(db, "", 0, bad, &out, &err_));
        terndb_config_free(bad);
        CHECK(out == NULL);
        CHECK(access("snapdir", F_OK) != 0 && access("promoted", F_OK) != 0);
        close_ok(db);
    }
    drop_dir(path);
}

/* ---- a process that ends without closing ------------------------------------------------------ */

/* Inserts the next row of t for ever, writing a byte to `out` after each commit is acknowledged. */
static void write_for_ever(const char *path, const char *mode, const char *durability, int out) {
    init();
    terndb_config *cfg = durability ? config("durability", durability, "snapshot_interval_ms", "20", NULL)
                         : mode     ? config("mode", mode, NULL)
                                    : NULL;
    terndb_conn *c = session(open_with(path, cfg));
    for (;;) {
        RUN(c, NULL, ENV_NEXT_T);
        if (write(out, "w", 1) != 1) _exit(1);
    }
}

/* Runs `write_for_ever` in a child, in `mode` when that is not null, killed `after_us` past its `acks`th
 * commit; how many commits it was answered in all. */
static int64_t killed_writing_in(const char *path, const char *mode, const char *durability, int acks, useconds_t after_us) {
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        write_for_ever(path, mode, durability, p[1]);
    }
    close(p[1]);
    char b[4096];
    int64_t n = 0;
    while (n < acks) {
        ssize_t k = read(p[0], b, 1);
        CHECK(k == 1);
        n += k;
    }
    usleep(after_us);
    kill(pid, SIGKILL);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    for (ssize_t k; (k = read(p[0], b, sizeof b)) > 0;) n += k;
    close(p[0]);
    return n;
}

static int64_t killed_writing(const char *path, const char *durability, int acks, useconds_t after_us) {
    return killed_writing_in(path, NULL, durability, acks, after_us);
}

/* Killed in or soon after an open that changes the mode, the other way each time. A round with no commit to
 * wait for is killed at a time after the start that covers the whole open. */
static void test_dir_sigkill_mode_change(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        int64_t rows = 3;
        for (int round = 0; round < 40; round++) {
            int waits = round % 4 == 3;
            int64_t acks = killed_writing_in(path, MODES[(m + 1 + round) % 2], NULL, waits, (useconds_t)(waits ? round * 50 : round * 12000));
            int64_t now = rows_in(path);
            if (now < rows + acks || now > rows + acks + 1)
                fprintf(stderr, "%s round %d: %lld rows, %lld acknowledged, %lld after\n", MODES[m], round, (long long)rows,
                        (long long)acks, (long long)now);
            CHECK(now >= rows + acks && now <= rows + acks + 1);
            rows = now;
        }
        drop_dir(path);
    }
}

static void test_dir_sigkill_mid_write(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        int64_t rows = 3;
        for (int round = 0; round < 12; round++) {
            int64_t acks = killed_writing(path, NULL, round % 4, (useconds_t)(round * 700));
            /* Every acknowledged row, and at most the one whose answer the kill cut off. */
            int64_t now = rows_in(path);
            if (now < rows + acks || now > rows + acks + 1)
                fprintf(stderr, "%s round %d: %lld rows, %lld acknowledged, %lld after\n", MODES[m], round, (long long)rows,
                        (long long)acks, (long long)now);
            CHECK(now >= rows + acks && now <= rows + acks + 1);
            rows = now;
        }
        drop_dir(path);
    }
}

/* Killed twice running, so that the second open recovers what the first had begun to. */
static void test_dir_sigkill_again(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        int64_t acks = 0;
        int rounds = 8;
        for (int i = 0; i < rounds; i++) acks += killed_writing(path, NULL, i % 3, (useconds_t)(i * 400));
        int64_t now = rows_in(path);
        CHECK(now >= 3 + acks && now <= 3 + acks + rounds);
        drop_dir(path);
    }
}

static void test_dir_sigkill_snapshot_durability(void) {
    init();
    char path[256];
    new_dir(path);
    terndb_conn *c;
    terndb_db *db = made(path, "memory", &c);
    terndb_conn_close(c);
    close_ok(db);
    int64_t rows = 3;
    for (int round = 0; round < 8; round++) {
        int64_t acks = killed_writing(path, "snapshot", 5 + round, (useconds_t)(round * 900));
        /* A prefix of what was committed, nothing of the last clean close or snapshot lost. */
        int64_t now = rows_in(path);
        CHECK(now >= rows && now <= rows + acks + 1);
        rows = now;
    }
    drop_dir(path);
}

/* The library takes the snapshots of `snapshot_interval_ms` itself: the host calls nothing after its
 * insert, and the row outlives a kill under `snapshot` durability. */
static void test_dir_timed_snapshot(void) {
    char path[256], b;
    new_dir(path);
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        init();
        terndb_config *cfg = config("mode", "memory", "durability", "snapshot", "snapshot_interval_ms", "200", NULL);
        terndb_conn *c = session(open_with(path, cfg));
        RUN(c, NULL, ENV_CREATE_T);
        RUN(c, NULL, ENV_INSERT_T);
        CHECK(write(p[1], "r", 1) == 1);
        pause();
    }
    CHECK(read(p[0], &b, 1) == 1);
    usleep(1500000);
    kill(pid, SIGKILL);
    CHECK(waitpid(pid, NULL, 0) == pid);
    init();
    CHECK(rows_in(path) == 3);
    drop_dir(path);
}

static void test_dir_exit_without_close(void) {
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        pid_t pid = fork();
        if (pid == 0) {
            init();
            terndb_conn *c;
            (void)made(path, MODES[m], &c);
            terndb_txn *t = NULL;
            EXPECT_OK(terndb_begin(c, NULL, &t, &err_));
            RUN(c, t, ENV_INSERT_4);
            exit(0); /* the C library's own exit, with the engine thread running */
        }
        end_well(pid);
        init();
        CHECK(rows_in(path) == 3);
        drop_dir(path);
    }
}

static void test_transaction_status_after_crash(void) {
    init();
    EACH_MODE(m) {
        for (int round = 0; round < 4; round++) {
            char path[256];
            new_dir(path);
            int p[2];
            CHECK(pipe(p) == 0);
            pid_t pid = fork();
            if (pid == 0) {
                terndb_conn *c;
                terndb_db *db = made(path, MODES[m], &c);
                terndb_conn *open_conn = session(db);
                uint64_t ids[3];
                terndb_txn *t[3];
                EXPECT_OK(terndb_begin(c, NULL, &t[0], &err_));
                RUN(c, t[0], ENV_NEXT_T);
                ids[0] = terndb_txn_id(t[0]);
                EXPECT_OK(terndb_commit(t[0], NULL, &err_));
                EXPECT_OK(terndb_begin(open_conn, NULL, &t[1], &err_));
                RUN(open_conn, t[1], ENV_CREATE_BIG);
                ids[1] = terndb_txn_id(t[1]);
                EXPECT_OK(terndb_begin(c, NULL, &t[2], &err_));
                RUN(c, t[2], ENV_NEXT_T);
                ids[2] = terndb_txn_id(t[2]);
                CHECK(write(p[1], ids, sizeof ids) == sizeof ids);
                (void)terndb_commit(t[2], NULL, NULL); /* killed about here */
                pause();
            }
            uint64_t ids[3];
            CHECK(read(p[0], ids, sizeof ids) == sizeof ids);
            usleep((useconds_t)(round * 1000));
            kill(pid, SIGKILL);
            CHECK(waitpid(pid, NULL, 0) == pid);
            close(p[0]);
            close(p[1]);
            terndb_db *db = open_with(path, NULL);
            int64_t rows = rows_of(db);
            terndb_conn *c = session(db);
            int32_t st = -1;
            uint64_t seq = 0;
            EXPECT_OK(terndb_transaction_status(c, ids[0], &st, &seq, &err_));
            CHECK(st == TERNDB_TXN_STATUS_COMMITTED && seq > 0);
            EXPECT_OK(terndb_transaction_status(c, ids[1], &st, NULL, &err_));
            CHECK(st == TERNDB_TXN_STATUS_ABORTED);
            /* The one the kill met in its commit: whatever is answered is what the table shows. */
            EXPECT_OK(terndb_transaction_status(c, ids[2], &st, NULL, &err_));
            CHECK(rows == (st == TERNDB_TXN_STATUS_COMMITTED ? 5 : 4));
            CHECK(st != TERNDB_TXN_STATUS_IN_PROGRESS);
            terndb_conn_close(c);
            close_ok(db);
            /* After a clean close the directory still says, and no guess is made of an id not given out. */
            db = open_with(path, NULL);
            c = session(db);
            uint64_t again = 0;
            EXPECT_OK(terndb_transaction_status(c, ids[0], &st, &again, &err_));
            CHECK(st == TERNDB_TXN_STATUS_COMMITTED && again == seq);
            EXPECT_OK(terndb_transaction_status(c, ids[1], &st, NULL, &err_));
            CHECK(st == TERNDB_TXN_STATUS_ABORTED);
            EXPECT_OK(terndb_transaction_status(c, ids[2], &st, NULL, &err_));
            CHECK(rows == (st == TERNDB_TXN_STATUS_COMMITTED ? 5 : 4));
            EXPECT_CODE("W2010", terndb_transaction_status(c, UINT64_MAX, &st, NULL, &err_));
            terndb_conn_close(c);
            close_ok(db);
            drop_dir(path);
        }
    }
}

/* ---- what is left behind ---------------------------------------------------------------------- */

static _Atomic int64_t live_octets;

static void *sum_alloc(void *ctx, size_t size, size_t align) {
    void *p = sys_alloc(ctx, size, align);
    if (p != NULL) atomic_fetch_add(&live_octets, (int64_t)size);
    return p;
}

static void sum_free(void *ctx, void *p, size_t size, size_t align) {
    (void)ctx, (void)align;
    atomic_fetch_sub(&live_octets, (int64_t)size);
    free(p);
}

static void test_dir_many_opens(void) {
    EXPECT_OK(terndb_init(TERNDB_ABI_VERSION, sum_alloc, sum_free, NULL, &err_));
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        terndb_conn_close(c);
        close_ok(db);
        int threads = 0, fds = 0;
        int64_t octets = 0;
        size_t handles = 0;
        for (int i = 0; i < 40; i++) {
            db = open_with(path, NULL);
            CHECK(rows_of(db) == 3);
            EXPECT_CODE("D4001", terndb_open(path, strlen(path), NULL, &(terndb_db *){NULL}, &err_));
            close_ok(db);
            terndb_op_free(terndb_open_async(path, strlen(path), NULL, NULL, 0));
            if (i % 8 == 7) {
                /* To the other mode and back. */
                db = open_mode(path, MODES[1 - m]);
                CHECK(rows_of(db) == 3);
                close_ok(db);
                close_ok(open_mode(path, MODES[m]));
            }
            if (i == 2) {
                threads = threads_now();
                fds = fds_now();
                octets = atomic_load(&live_octets);
                handles = terndb_debug_live_handles();
            }
            if (i > 2) {
                CHECK(threads_now() == threads);
                CHECK(fds_now() == fds);
                CHECK(terndb_debug_live_handles() == handles);
            }
        }
        /* A debug build keeps freed handles for good (§2.4 rule 2), so only a release one is level. */
        int64_t left = atomic_load(&live_octets) - octets;
        if (left != 0) fprintf(stderr, "%s: %lld octets more after 37 opens\n", MODES[m], (long long)left);
        if (!terndb_debug_checks()) CHECK(left == 0);
        drop_dir(path);
    }
}

static void test_dir_two_at_once(void) {
    init();
    char a[256], b[256];
    new_dir(a);
    new_dir(b);
    terndb_conn *ca, *cb;
    terndb_db *da = made(a, "memory", &ca), *db = made(b, "disk", &cb);
    RUN(ca, NULL, ENV_INSERT_4);
    CHECK(rows_of(da) == 4 && rows_of(db) == 3);
    terndb_conn_close(ca);
    close_ok(da);
    RUN(cb, NULL, ENV_INSERT_4);
    terndb_conn_close(cb);
    close_ok(db);
    CHECK(rows_in(a) == 4 && rows_in(b) == 4);
    drop_dir(a);
    drop_dir(b);
}

struct writer { terndb_conn *c; int64_t ok; char last[8]; };

/* Adds rows until the database is closed under it. */
static void *writer_main(void *arg) {
    struct writer *w = arg;
    for (;;) {
        ends_with(w->c, ENV_NEXT_T, ENV_NEXT_T_LEN, w->last);
        if (w->last[0] == 0) w->ok++;
        else if (strcmp(w->last, "C1006") == 0 || strcmp(w->last, "T1007") == 0) return NULL;
    }
}

/* Closed by one thread while four others write: each acknowledged row is kept, and at most the one
 * each was still waiting for besides. */
static void test_dir_close_while_writing(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_conn *c;
        terndb_db *db = made(path, MODES[m], &c);
        struct writer w[4];
        pthread_t t[4];
        memset(w, 0, sizeof w);
        for (int i = 0; i < 4; i++) {
            w[i].c = session(db);
            CHECK(pthread_create(&t[i], NULL, writer_main, &w[i]) == 0);
        }
        for (int i = 0; i < 5; i++) {
            usleep(30000);
            if (m == 0) EXPECT_OK(terndb_snapshot(db, "", 0, &err_));
        }
        close_ok(db);
        int64_t ok = 0;
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
            ok += w[i].ok;
            terndb_conn_close(w[i].c);
        }
        terndb_conn_close(c);
        CHECK(ok > 0);
        int64_t rows = rows_in(path);
        CHECK(rows >= 3 + ok && rows <= 3 + ok + 4);
        drop_dir(path);
    }
}

static void test_dir_close_during_snapshot(void) {
    init();
    char path[256];
    new_dir(path);
    terndb_conn *c;
    terndb_db *db = made(path, "memory", &c);
    terndb_conn_close(c);
    close_ok(db);
    for (int i = 0; i < 12; i++) {
        db = open_with(path, NULL);
        c = session(db);
        RUN(c, NULL, ENV_NEXT_T);
        terndb_op *ops[2] = {terndb_snapshot_async(db, "", 0, NULL, 0), terndb_snapshot_async(db, "", 0, NULL, 0)};
        usleep((useconds_t)(i * 300));
        close_ok(db);
        for (int k = 0; k < 2; k++) {
            CHECK(terndb_op_wait(ops[k], 5000 * SLOWER) == 1);
            terndb_error *e = NULL;
            if (terndb_op_error(ops[k], &e) != 0) CHECK(strcmp(code_of(e), "T1007") == 0);
            terndb_error_free(e);
            terndb_op_free(ops[k]);
        }
        terndb_conn_close(c);
        CHECK(rows_in(path) == 4 + i);
    }
    drop_dir(path);
}

/* A directory reached through a symbolic link is the same database, and the same lock. */
static void test_dir_symlink(void) {
    init();
    EACH_MODE(m) {
        char path[256], real[300], link_[300];
        new_dir(path);
        snprintf(real, sizeof real, "%s/real", path);
        snprintf(link_, sizeof link_, "%s/link", path);
        CHECK(mkdir(real, 0700) == 0 && symlink(real, link_) == 0);
        terndb_conn *c;
        terndb_db *db = made(link_, MODES[m], &c);
        refused(real, NULL, "D4001", NULL, NULL);
        refused(link_, NULL, "D4001", NULL, NULL);
        terndb_conn_close(c);
        close_ok(db);
        CHECK(rows_in(real) == 3 && rows_in(link_) == 3);
        drop_dir(path);
    }
}

static void test_dir_wal_metric(void) {
    init();
    EACH_MODE(m) {
        char path[256];
        new_dir(path);
        terndb_db *db = open_mode(path, MODES[m]);
        terndb_metrics *s = NULL;
        EXPECT_OK(terndb_metrics_snapshot(db, &s, &err_));
        int64_t before = metric(s, "terndb.wal.bytes", NULL);
        terndb_metrics_free(s);
        terndb_conn *c = session(db);
        RUN(c, NULL, ENV_CREATE_T);
        RUN(c, NULL, ENV_INSERT_T);
        terndb_conn_close(c);
        int64_t after = before;
        for (int i = 0; i < 200 * SLOWER && after == before; i++) {
            EXPECT_OK(terndb_metrics_snapshot(db, &s, &err_));
            after = metric(s, "terndb.wal.bytes", NULL);
            terndb_metrics_free(s);
            if (after == before) usleep(10000);
        }
        CHECK(after > before);
        close_ok(db);
        drop_dir(path);
    }
}
