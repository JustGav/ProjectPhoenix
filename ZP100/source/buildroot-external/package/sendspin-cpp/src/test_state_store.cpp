// Host test for zp100_state_store.h: blobs survive a new store instance, writes are atomic,
// owner-only, skipped when unchanged, and keys cannot escape the directory.
#include "zp100_state_store.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>

static int fails = 0;
#define CHECK(cond, msg)                                    \
    do {                                                    \
        if (!(cond)) {                                      \
            std::fprintf(stderr, "FAIL: %s\n", msg);        \
            fails++;                                        \
        } else {                                            \
            std::printf("PASS: %s\n", msg);                 \
        }                                                   \
    } while (0)

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string dir = std::string(argv[1]) + "/sendspin";
    uint8_t key[32], out[64];
    for (int i = 0; i < 32; i++) key[i] = static_cast<uint8_t>(i * 7 + 1);

    {
        zp100::StateStore s(dir);
        CHECK(!s.read("keypair", out, sizeof out).has_value(), "absent key reads as nullopt");
        CHECK(s.write("keypair", key, sizeof key), "write keypair");
        struct stat st;
        CHECK(stat(dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700, "directory is 0700");
        CHECK(stat((dir + "/keypair").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
              "blob file is 0600");
        CHECK(stat((dir + "/keypair.tmp").c_str(), &st) != 0, "no temp file left behind");
    }
    {
        zp100::StateStore s(dir);  // a restart: new instance, same directory
        auto n = s.read("keypair", out, sizeof out);
        CHECK(n.has_value() && *n == 32 && std::memcmp(out, key, 32) == 0,
              "keypair survives a restart");
        uint8_t small[8];
        CHECK(!s.read("keypair", small, sizeof small).has_value(),
              "blob longer than the buffer reads as nullopt");

        struct stat a, b;
        stat((dir + "/keypair").c_str(), &a);
        CHECK(s.write("keypair", key, sizeof key), "rewrite of the same bytes succeeds");
        stat((dir + "/keypair").c_str(), &b);
        CHECK(a.st_ino == b.st_ino, "unchanged blob is not rewritten");

        key[0] ^= 0xff;
        CHECK(s.write("keypair", key, sizeof key), "changed blob is written");
        n = s.read("keypair", out, sizeof out);
        CHECK(n.has_value() && out[0] == key[0], "changed blob reads back");

        uint8_t rec[64] = {0};
        CHECK(s.write("rec_0", rec, sizeof rec) && s.read("rec_0", out, sizeof out) == 64u,
              "zeroed record slot is stored (revocation)");

        CHECK(!s.write("../escape", key, 4), "key with a path is refused");
        CHECK(!s.write("Rec/0", key, 4), "key with a slash is refused");
        CHECK(!s.write("", key, 4), "empty key is refused");
        CHECK(stat((std::string(argv[1]) + "/escape").c_str(), &a) != 0,
              "nothing written outside the directory");
    }
    if (fails) return 1;
    std::printf("ALL_STATE_STORE_TESTS_PASSED\n");
    return 0;
}
