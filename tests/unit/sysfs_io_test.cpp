/* SPDX-License-Identifier: BSD-2-Clause */

#include <string>
#include <vector>
#include <fcntl.h>

#include "vfs_test.h"
#include "user_io_test.h"

extern "C" {
    #include <tilck/common/page_size.h>
    #include <tilck/kernel/sched.h>
    #include <tilck/mods/sysfs.h>
    #include <tilck/mods/sysfs_utils.h>
}

using namespace std;

/*
 * The sysfs files that are read in pieces, longer than the one-shot limit
 * (SYSFS_LOAD_STORE_MAX): an immutable string, the kind of the kernel
 * options' strings, and a text that load() generates into the handle's
 * buffer at open, the kind of the ACPI `value` and `methods` files. Each
 * one is read in one read() and in small pieces, and must be whole both ways.
 */

static const size_t limit = SYSFS_LOAD_STORE_MAX;
static const size_t text_len = 3 * limit + 17;
static int text_loads;

static string make_text(size_t len, char base)
{
    string s(len, ' ');

    for (size_t i = 0; i < len; i++)
        s[i] = static_cast<char>(base + i % 26);

    return s;
}

static offt
text_get_buf_sz(struct sysobj *obj, void *data)
{
    return static_cast<offt>(PAGE_SIZE);
}

static offt
text_load(struct sysobj *obj, void *data, void *buf, offt sz, offt off)
{
    const string text = make_text(text_len, 'A');
    const size_t n = min(text.size(), static_cast<size_t>(sz));

    memcpy(buf, text.data(), n);
    text_loads++;
    return static_cast<offt>(n);
}

/*
 * As the load() of sysobj_ptype_databuf, in a buffer where every byte that it
 * does not set is garbage: as in the heap, but at each run of the tests.
 */
static offt
data_load(struct sysobj *obj, void *data, void *buf, offt sz, offt off)
{
    memset(buf, '#', static_cast<size_t>(sz));
    return sysobj_ptype_databuf.load(obj, data, buf, sz, off);
}

static int store_calls;

static offt
failing_load(struct sysobj *obj, void *data, void *buf, offt sz, offt off)
{
    return -EIO;
}

static offt
failing_store(struct sysobj *obj, void *data, void *buf, offt sz)
{
    store_calls++;
    return -EIO;
}

/* Callbacks that need the preemption to be as it was when the test began */
static int preempt_count;
static int preemptable_calls;

static offt
preemptable_load(struct sysobj *obj, void *data, void *buf, offt sz, offt off)
{
    EXPECT_EQ(get_preempt_disable_count(), preempt_count);
    preemptable_calls++;
    return data_load(obj, data, buf, sz, off);
}

static offt
preemptable_store(struct sysobj *obj, void *data, void *buf, offt sz)
{
    EXPECT_EQ(get_preempt_disable_count(), preempt_count);
    preemptable_calls++;
    return sysobj_ptype_databuf.store(obj, data, buf, sz);
}

/*
 * A stream property: each load() consumes `stream_len` bytes, and what does
 * not reach the reader is reported to on_undelivered(), recorded here.
 */

static const size_t stream_len = 100;
static int undelivered_calls;
static string undelivered_buf;
static offt undelivered_delivered;

/* "User" memory for the cursors: see user_io_test.h */
alignas(PAGE_SIZE) static char ubuf[2 * PAGE_SIZE];

static offt
stream_load(struct sysobj *obj, void *data, void *buf, offt sz, offt off)
{
    const string text = make_text(stream_len, 'S');
    const size_t n = min(text.size(), static_cast<size_t>(sz));

    memcpy(buf, text.data(), n);
    return static_cast<offt>(n);
}

static void
stream_on_undelivered(struct sysobj *obj,
                      void *data,
                      const void *buf,
                      offt len,
                      offt delivered)
{
    undelivered_calls++;
    undelivered_buf.assign(static_cast<const char *>(buf),
                           static_cast<size_t>(len));
    undelivered_delivered = delivered;
}

class sysfs_io : public vfs_test_base {

protected:

    string imm_str;
    ulong ulong_val;
    long long_val;
    bool bool_val;
    char data[16];
    struct sysfs_buffer databuf;
    struct sysobj_prop_type text_type, stream_type, data_type;
    struct sysobj_prop prop_imm, prop_unset, prop_text, prop_stream;
    struct sysobj_prop prop_ulong, prop_long, prop_bool, prop_data;
    struct sysobj_prop *props[9];
    struct sysobj_type type;
    NoWalk no_walk;

    void SetUp() override {

        struct mnt_fs *fs;
        struct sysobj *root, *obj;

        vfs_test_base::SetUp();

        imm_str = make_text(2 * limit + 5, 'a');
        ulong_val = 0;
        long_val = 0;
        bool_val = false;
        memset(data, '.', sizeof(data));
        databuf = { data, sizeof(data), sizeof(data) };
        text_loads = 0;
        undelivered_calls = 0;
        undelivered_buf.clear();
        undelivered_delivered = -1;
        set_user_copy_fault(0, 0, -1);

        text_type = {};
        text_type.buf_type = SYSFS_BUF_BUFFERED;
        text_type.get_buf_sz = &text_get_buf_sz;
        text_type.load = &text_load;

        stream_type = {};
        stream_type.buf_type = SYSFS_BUF_STREAM;
        stream_type.load = &stream_load;
        stream_type.on_undelivered = &stream_on_undelivered;

        data_type = sysobj_ptype_databuf;
        data_type.load = &data_load;

        prop_imm = { "imm", &sysobj_ptype_imm_string };
        prop_unset = { "unset", &sysobj_ptype_imm_string };
        prop_text = { "text", &text_type };
        prop_stream = { "stream", &stream_type };
        prop_ulong = { "ulong", &sysobj_ptype_rw_ulong };
        prop_long = { "long", &sysobj_ptype_rw_long };
        prop_bool = { "bool", &sysobj_ptype_rw_bool };
        prop_data = { "data", &data_type };

        props[0] = &prop_imm;
        props[1] = &prop_unset;
        props[2] = &prop_text;
        props[3] = &prop_stream;
        props[4] = &prop_ulong;
        props[5] = &prop_long;
        props[6] = &prop_bool;
        props[7] = &prop_data;
        props[8] = nullptr;
        type = { "test", props };

        fs = create_sysfs();
        ASSERT_TRUE(fs != nullptr);
        mp_init(fs);

        root = sysfs_create_empty_obj();
        ASSERT_TRUE(root != nullptr);
        ASSERT_EQ(sysfs_register_obj(fs, nullptr, nullptr, root), 0);

        obj = sysfs_create_obj(&type,
                               nullptr,                      /* hooks */
                               imm_str.data(),               /* `imm` */
                               nullptr,                      /* `unset` */
                               nullptr,                      /* `text` */
                               nullptr,                      /* `stream` */
                               &ulong_val,                   /* `ulong` */
                               &long_val,                    /* `long` */
                               &bool_val,                    /* `bool` */
                               &databuf);                    /* `data` */

        ASSERT_TRUE(obj != nullptr);
        ASSERT_EQ(sysfs_register_obj(fs, root, "t", obj), 0);
    }

    /* The result of an open() with the flags `fl`: the handle is closed */
    int open_result(const char *path, int fl) {

        fs_handle h = nullptr;
        const int rc = vfs_open(path, &h, fl, 0);

        if (!rc)
            vfs_close(h);

        return rc;
    }

    /* The file in one read(), which must find all of it, then EOF */
    string read_once(const char *path) {

        vector<char> buf(4 * PAGE_SIZE);
        fs_handle h = nullptr;
        string s;
        ssize_t rc;

        EXPECT_EQ(vfs_open(path, &h, O_RDONLY, 0), 0);

        if (!h)
            return s;

        rc = vfs_read(h, buf.data(), buf.size());
        EXPECT_GE(rc, 0);

        if (rc > 0)
            s.assign(buf.data(), static_cast<size_t>(rc));

        EXPECT_EQ(vfs_read(h, buf.data(), buf.size()), 0);
        vfs_close(h);
        return s;
    }

    /* The file in reads of `piece` bytes, until EOF */
    string read_in_pieces(const char *path, size_t piece) {

        vector<char> buf(piece);
        fs_handle h = nullptr;
        string s;
        ssize_t rc;

        EXPECT_EQ(vfs_open(path, &h, O_RDONLY, 0), 0);

        if (!h)
            return s;

        while ((rc = vfs_read(h, buf.data(), piece)) > 0) {
            EXPECT_LE(static_cast<size_t>(rc), piece);
            s.append(buf.data(), static_cast<size_t>(rc));
        }

        EXPECT_EQ(rc, 0);
        vfs_close(h);
        return s;
    }

    /* `text` to the file, in one write() that must take all of it */
    void write_once(const char *path, const string &text) {

        vector<char> buf(text.begin(), text.end());
        fs_handle h = nullptr;

        ASSERT_EQ(vfs_open(path, &h, O_WRONLY, 0), 0);
        EXPECT_EQ(vfs_write(h, buf.data(), buf.size()),
                  static_cast<ssize_t>(buf.size()));

        vfs_close(h);
    }

    void TearDown() override {
        set_user_copy_fault(0, 0, -1);
        vfs_test_base::TearDown();
    }

    /* One read() of the stream into `len` bytes of "user" memory at `dst` */
    ssize_t read_stream(char *dst, size_t len, struct io_cursor *c) {

        fs_handle h = nullptr;
        ssize_t rc;

        EXPECT_EQ(vfs_open("/t/stream", &h, O_RDONLY, 0), 0);

        if (!h)
            return -1;

        io_cursor_user(c, dst, len);
        rc = vfs_read_io(h, c);
        vfs_close(h);
        return rc;
    }

    size_t size_of(const char *path) {

        struct k_stat64 st = {};
        EXPECT_EQ(vfs_stat64(path, &st, true), 0);
        return static_cast<size_t>(st.st_size);
    }
};

TEST_F(sysfs_io, imm_string_in_one_read_and_in_pieces)
{
    const string expected = imm_str + "\n";

    ASSERT_GT(expected.size(), limit);
    EXPECT_EQ(size_of("/t/imm"), expected.size());
    EXPECT_EQ(read_once("/t/imm"), expected);
    EXPECT_EQ(read_in_pieces("/t/imm", 7), expected);
}

TEST_F(sysfs_io, imm_string_unset_is_an_empty_file)
{
    EXPECT_EQ(size_of("/t/unset"), 0u);
    EXPECT_EQ(read_once("/t/unset"), "");
    EXPECT_EQ(read_in_pieces("/t/unset", 7), "");
}

/* An empty file takes the same seeks as any other */
TEST_F(sysfs_io, imm_string_unset_seek_past_the_end)
{
    fs_handle h = nullptr;
    char buf[16];

    ASSERT_EQ(vfs_open("/t/unset", &h, O_RDONLY, 0), 0);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_END), 0);
    EXPECT_EQ(vfs_seek(h, 5, SEEK_SET), 5);
    EXPECT_EQ(vfs_read(h, buf, sizeof(buf)), 0);
    vfs_close(h);
}

TEST_F(sysfs_io, oneshot_in_one_read_and_in_pieces)
{
    const string expected = "1234567\n";

    ulong_val = 1234567;
    EXPECT_EQ(size_of("/t/ulong"), limit);
    EXPECT_EQ(read_once("/t/ulong"), expected);
    EXPECT_EQ(read_in_pieces("/t/ulong", 1), expected);
    EXPECT_EQ(read_in_pieces("/t/ulong", 3), expected);
}

/*
 * A one-shot file that has been read whole is at its end, also if the property
 * has a longer text by then. A seek to the start shows the new text.
 */
TEST_F(sysfs_io, oneshot_changed_after_a_whole_read)
{
    fs_handle h = nullptr;
    char buf[16];

    ulong_val = 99;
    ASSERT_EQ(vfs_open("/t/ulong", &h, O_RDONLY, 0), 0);
    ASSERT_EQ(vfs_read(h, buf, sizeof(buf)), 3);
    EXPECT_EQ(memcmp(buf, "99\n", 3), 0);

    ulong_val = 100;
    EXPECT_EQ(vfs_read(h, buf, sizeof(buf)), 0);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_CUR), 3);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_SET), 0);
    ASSERT_EQ(vfs_read(h, buf, sizeof(buf)), 4);
    EXPECT_EQ(memcmp(buf, "100\n", 4), 0);
    vfs_close(h);
}

TEST_F(sysfs_io, buffered_in_one_read_and_in_pieces)
{
    const string expected = make_text(text_len, 'A');

    ASSERT_GT(expected.size(), limit);
    EXPECT_EQ(read_once("/t/text"), expected);
    EXPECT_EQ(read_in_pieces("/t/text", 7), expected);

    /* Loaded once per open, not once per read */
    EXPECT_EQ(text_loads, 2);
}

TEST_F(sysfs_io, buffered_read_past_the_end_after_a_seek)
{
    const offt end = static_cast<offt>(text_len);
    fs_handle h = nullptr;
    char buf[16];

    ASSERT_EQ(vfs_open("/t/text", &h, O_RDONLY, 0), 0);
    EXPECT_EQ(vfs_seek(h, end + 100, SEEK_SET), end + 100);
    EXPECT_EQ(vfs_read(h, buf, sizeof(buf)), 0);
    EXPECT_EQ(vfs_seek(h, end, SEEK_SET), end);
    EXPECT_EQ(vfs_read(h, buf, sizeof(buf)), 0);
    vfs_close(h);
}

/* As on Linux, on a file of its sysfs that has a size and can be written */
TEST_F(sysfs_io, buffered_write_up_to_the_end_and_past_it)
{
    const offt end = sizeof(data);
    char buf[] = "abcd";
    fs_handle h = nullptr;

    ASSERT_EQ(vfs_open("/t/data", &h, O_RDWR, 0), 0);
    EXPECT_EQ(vfs_seek(h, end + 1, SEEK_SET), end + 1);
    EXPECT_EQ(vfs_write(h, buf, 4), -EFBIG);
    EXPECT_EQ(vfs_pwrite(h, buf, 4, end), -EFBIG);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_CUR), end + 1);

    /* Two bytes before the end: that is how many of them it takes */
    EXPECT_EQ(vfs_seek(h, end - 2, SEEK_SET), end - 2);
    EXPECT_EQ(vfs_write(h, buf, 4), 2);
    EXPECT_EQ(vfs_write(h, buf, 4), -EFBIG);
    vfs_close(h);

    EXPECT_EQ(string(data, sizeof(data)), "..............ab");
}

/*
 * Every write of a handle leaves its data to be stored at the close, also when
 * one before it did. After that, sync() has nothing to do with the handle.
 */
TEST_F(sysfs_io, buffered_writes_on_one_handle)
{
    char buf[] = "abcdef";
    fs_handle h = nullptr;
    struct mnt_fs *fs;

    ASSERT_EQ(vfs_open("/t/data", &h, O_WRONLY, 0), 0);
    fs = static_cast<struct fs_handle_base *>(h)->fs;
    EXPECT_EQ(vfs_write(h, buf, 2), 2);
    EXPECT_EQ(vfs_write(h, buf + 2, 2), 2);
    EXPECT_EQ(vfs_write(h, buf + 4, 2), 2);
    EXPECT_EQ(string(data, sizeof(data)), "................");
    vfs_close(h);

    ASSERT_EQ(string(data, sizeof(data)), "abcdef..........");
    fs->fsops->syncfs(fs);
}

/* sync() stores what an open handle has written, and the next writes too */
TEST_F(sysfs_io, buffered_write_and_sync)
{
    char buf[] = "abcd";
    fs_handle h = nullptr;
    struct mnt_fs *fs;

    ASSERT_EQ(vfs_open("/t/data", &h, O_WRONLY, 0), 0);
    fs = static_cast<struct fs_handle_base *>(h)->fs;

    EXPECT_EQ(vfs_write(h, buf, 2), 2);
    fs->fsops->syncfs(fs);
    EXPECT_EQ(string(data, sizeof(data)), "ab..............");

    EXPECT_EQ(vfs_write(h, buf + 2, 2), 2);
    fs->fsops->syncfs(fs);
    EXPECT_EQ(string(data, sizeof(data)), "abcd............");

    vfs_close(h);
    EXPECT_EQ(string(data, sizeof(data)), "abcd............");
}

/* The callbacks of a file with a buffer can sleep, whoever calls them */
TEST_F(sysfs_io, buffered_callbacks_can_sleep)
{
    char buf[] = "abcd";
    fs_handle h = nullptr;
    struct mnt_fs *fs;

    data_type.load = &preemptable_load;
    data_type.store = &preemptable_store;
    preempt_count = get_preempt_disable_count();
    preemptable_calls = 0;

    ASSERT_EQ(vfs_open("/t/data", &h, O_RDWR, 0), 0);
    fs = static_cast<struct fs_handle_base *>(h)->fs;

    EXPECT_EQ(vfs_write(h, buf, 1), 1);
    fs->fsops->syncfs(fs);
    EXPECT_EQ(vfs_write(h, buf, 1), 1);
    EXPECT_EQ(static_cast<struct fs_handle_base *>(h)->fops->sync(h), 0);
    EXPECT_EQ(vfs_write(h, buf, 1), 1);
    vfs_close(h);

    EXPECT_EQ(preemptable_calls, 4);     /* load() once, store() three times */
}

/* A store() that fails is not tried again, by sync() nor by the close */
TEST_F(sysfs_io, buffered_store_that_fails)
{
    char buf[] = "ab";
    fs_handle h = nullptr;
    struct mnt_fs *fs;

    data_type.store = &failing_store;

    for (int i = 0; i < 2; i++) {

        store_calls = 0;
        ASSERT_EQ(vfs_open("/t/data", &h, O_WRONLY, 0), 0);
        fs = static_cast<struct fs_handle_base *>(h)->fs;
        EXPECT_EQ(vfs_write(h, buf, 2), 2);

        if (i)
            fs->fsops->syncfs(fs);

        vfs_close(h);
        fs->fsops->syncfs(fs);
        EXPECT_EQ(store_calls, 1);
    }
}

/* An open() that fails, as load() does, leaves everything as it was */
TEST_F(sysfs_io, buffered_open_that_fails)
{
    fs_handle h = nullptr;
    struct mnt_fs *fs;
    int fs_refs, inode_refs;
    vfs_inode_ptr_t inode;

    ASSERT_EQ(vfs_open("/t/data", &h, O_RDONLY, 0), 0);
    fs = static_cast<struct fs_handle_base *>(h)->fs;
    inode = fs->fsops->get_inode(h);
    fs_refs = get_ref_count(fs);
    inode_refs = fs->fsops->retain_inode(fs, inode);

    data_type.load = &failing_load;

    for (int i = 0; i < 3; i++) {
        fs_handle h2 = nullptr;
        EXPECT_EQ(vfs_open("/t/data", &h2, O_RDONLY, 0), -EIO);
        EXPECT_EQ(get_ref_count(fs), fs_refs);
    }

    EXPECT_EQ(fs->fsops->release_inode(fs, inode), inode_refs - 1);
    vfs_close(h);
}

/* As in any file: there are zeroes between the end of the data and a write */
TEST_F(sysfs_io, buffered_write_past_the_end_of_the_data)
{
    const string expected("....\0\0\0\0ab\0\0cd", 14);
    char buf[] = "abcd";
    char all[sizeof(data)];
    fs_handle h = nullptr;

    databuf.used = 4;
    ASSERT_EQ(vfs_open("/t/data", &h, O_RDWR, 0), 0);
    EXPECT_EQ(vfs_seek(h, 8, SEEK_SET), 8);
    EXPECT_EQ(vfs_write(h, buf, 2), 2);
    EXPECT_EQ(vfs_pwrite(h, buf + 2, 2, 12), 2);

    EXPECT_EQ(vfs_seek(h, 0, SEEK_SET), 0);
    ASSERT_EQ(vfs_read(h, all, sizeof(all)), 14);
    EXPECT_EQ(string(all, 14), expected);
    vfs_close(h);

    ASSERT_EQ(databuf.used, 14u);
    EXPECT_EQ(string(data, 14), expected);
}

TEST_F(sysfs_io, stream_copy_stopped_short_reports_the_rest)
{
    const string expected = make_text(stream_len, 'S');
    char *const page2 = ubuf + PAGE_SIZE;
    struct io_cursor c;

    if (!is_test_user_mem(ubuf, sizeof(ubuf)))
        GTEST_SKIP() << "static data above BASE_VA on this host";

    /* The reader's buffer crosses into a second page, "unmapped" */
    set_user_copy_fault((ulong)page2, (ulong)page2 + PAGE_SIZE, 0);

    EXPECT_EQ(read_stream(page2 - 40, stream_len, &c), 40);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(memcmp(page2 - 40, expected.data(), 40), 0);
    EXPECT_EQ(undelivered_calls, 1);
    EXPECT_EQ(undelivered_buf, expected);
    EXPECT_EQ(undelivered_delivered, 40);

    /* Nothing reached the reader: the copy's error, all of it reported */
    EXPECT_EQ(read_stream(page2, stream_len, &c), -EFAULT);
    EXPECT_EQ(undelivered_calls, 2);
    EXPECT_EQ(undelivered_buf, expected);
    EXPECT_EQ(undelivered_delivered, 0);
}

/*
 * A stream has no position, so the VFS does not take the lock of the handle for
 * it: a read() there can wait forever. All the other files have one.
 */
TEST_F(sysfs_io, only_a_stream_has_no_position)
{
    fs_handle h = nullptr;
    char c = 0;

    ASSERT_EQ(vfs_open("/t/stream", &h, O_RDONLY, 0), 0);
    EXPECT_EQ(static_cast<struct fs_handle_base *>(h)->fops->seek, nullptr);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_SET), -ESPIPE);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_CUR), -ESPIPE);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_END), -ESPIPE);
    EXPECT_EQ(vfs_pread(h, &c, 1, 0), -ESPIPE);
    EXPECT_EQ(vfs_pwrite(h, &c, 1, 0), -ESPIPE);
    vfs_close(h);

    for (const char *path : { "/t/imm", "/t/text", "/t/ulong", "/t" }) {
        ASSERT_EQ(vfs_open(path, &h, O_RDONLY, 0), 0) << path;
        EXPECT_EQ(vfs_seek(h, 1, SEEK_SET), 1) << path;
        EXPECT_NE(vfs_pread(h, &c, 1, 0), -ESPIPE) << path;
        vfs_close(h);
    }
}

TEST_F(sysfs_io, stream_copy_complete_reports_nothing)
{
    const string expected = make_text(stream_len, 'S');
    struct io_cursor c;

    if (!is_test_user_mem(ubuf, sizeof(ubuf)))
        GTEST_SKIP() << "static data above BASE_VA on this host";

    EXPECT_EQ(read_stream(ubuf + PAGE_SIZE - 40, stream_len, &c),
              static_cast<ssize_t>(stream_len));

    EXPECT_EQ(c.err, 0);
    EXPECT_EQ(memcmp(ubuf + PAGE_SIZE - 40, expected.data(), stream_len), 0);
    EXPECT_EQ(undelivered_calls, 0);
}

/*
 * A number property parses the start of what is written to it: also of a
 * write longer than its buffer for the text of a number, which must not be
 * copied past that buffer, and of a write shorter than it, without newline.
 */
TEST_F(sysfs_io, number_store_of_long_and_short_writes)
{
    write_once("/t/ulong", "123\n" + string(limit - 4, ' '));
    EXPECT_EQ(ulong_val, 123ul);

    write_once("/t/long", "-123\n" + string(limit - 5, ' '));
    EXPECT_EQ(long_val, -123l);

    write_once("/t/ulong", "7");
    EXPECT_EQ(ulong_val, 7ul);

    write_once("/t/long", "-7");
    EXPECT_EQ(long_val, -7l);
}

/* A bool property takes "0" and "1", with or without newline, and no more */
TEST_F(sysfs_io, bool_store)
{
    write_once("/t/bool", "1\n");
    EXPECT_TRUE(bool_val);

    write_once("/t/bool", "0\n");
    EXPECT_FALSE(bool_val);

    write_once("/t/bool", "1");
    EXPECT_TRUE(bool_val);

    write_once("/t/bool", "0");
    EXPECT_FALSE(bool_val);

    write_once("/t/bool", "11\n");
    EXPECT_FALSE(bool_val);

    write_once("/t/bool", "2\n");
    EXPECT_FALSE(bool_val);
}

/*
 * A file has the permission bits for what its property can do, until a chmod().
 * An open() needs both: the bits, and a property that can do that.
 */
TEST_F(sysfs_io, open_needs_the_permission_bits)
{
    static const struct {
        const char *path;
        mode_t initial;
        bool has_store;
    } files[] = {
        { "/t/ulong", 0600, true  },
        { "/t/imm",   0400, false },
    };

    for (const auto &f : files) {

        struct k_stat64 st;
        ASSERT_EQ(vfs_stat64(f.path, &st, true), 0) << f.path;
        EXPECT_EQ(st.st_mode, S_IFREG | f.initial) << f.path;

        for (mode_t mode : { 0000, 0200, 0400, 0600 }) {

            const bool can_read = mode & 0400;
            const bool can_write = (mode & 0200) && f.has_store;

            ASSERT_EQ(vfs_chmod(f.path, mode), 0) << f.path;
            ASSERT_EQ(vfs_stat64(f.path, &st, true), 0) << f.path;
            EXPECT_EQ(st.st_mode, S_IFREG | mode) << f.path;

            EXPECT_EQ(open_result(f.path, O_RDONLY),
                      can_read ? 0 : -EACCES) << f.path << " " << mode;

            EXPECT_EQ(open_result(f.path, O_WRONLY),
                      can_write ? 0 : -EACCES) << f.path << " " << mode;

            EXPECT_EQ(open_result(f.path, O_RDWR),
                      can_read && can_write ? 0 : -EACCES)
                << f.path << " " << mode;
        }

        EXPECT_EQ(vfs_chmod(f.path, 04600), -EPERM) << f.path;
    }
}
