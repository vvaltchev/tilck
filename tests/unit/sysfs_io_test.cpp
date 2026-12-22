/* SPDX-License-Identifier: BSD-2-Clause */

#include <string>
#include <vector>
#include <fcntl.h>

#include "vfs_test.h"

extern "C" {
    #include <tilck/common/page_size.h>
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

class sysfs_io : public vfs_test_base {

protected:

    string imm_str;
    struct sysobj_prop_type text_type;
    struct sysobj_prop prop_imm, prop_unset, prop_text;
    struct sysobj_prop *props[4];
    struct sysobj_type type;

    void SetUp() override {

        struct mnt_fs *fs;
        struct sysobj *root, *obj;

        vfs_test_base::SetUp();

        imm_str = make_text(2 * limit + 5, 'a');
        text_loads = 0;

        text_type = {};
        text_type.buf_type = SYSFS_BUF_BUFFERED;
        text_type.get_buf_sz = &text_get_buf_sz;
        text_type.load = &text_load;

        prop_imm = { "imm", &sysobj_ptype_imm_string };
        prop_unset = { "unset", &sysobj_ptype_imm_string };
        prop_text = { "text", &text_type };

        props[0] = &prop_imm;
        props[1] = &prop_unset;
        props[2] = &prop_text;
        props[3] = nullptr;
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
                               nullptr);                     /* `text` */

        ASSERT_TRUE(obj != nullptr);
        ASSERT_EQ(sysfs_register_obj(fs, root, "t", obj), 0);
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
