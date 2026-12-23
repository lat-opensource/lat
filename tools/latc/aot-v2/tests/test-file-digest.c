/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "lat-file-digest.h"

int main(void)
{
    static const char empty[] =
        "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262";
    static const char abc[] =
        "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85";
    static const char multiblock[] =
        "d90d62e6b738b6e9066d0f8605e0e688b3f1a8daf1631a6dd09f89821cc21574";
    g_autofree char *empty_hex = lat_file_digest_hex(NULL, 0);
    g_autofree char *abc_hex = lat_file_digest_hex("abc", 3);
    g_assert_cmpstr(empty_hex, ==, empty);
    g_assert_cmpstr(abc_hex, ==, abc);

    uint8_t data[65539], one_shot[32], streaming[32];
    for (size_t i = 0; i < sizeof(data); i++) {
        data[i] = i % 251;
    }
    lat_file_digest_bytes(data, sizeof(data), one_shot);
    g_autoptr(LatFileDigest) hash = lat_file_digest_new();
    lat_file_digest_update(hash, data, 127);
    lat_file_digest_update(hash, data + 127, 65536 - 127);
    lat_file_digest_update(hash, data + 65536, 3);
    g_assert_cmpstr(lat_file_digest_get_hex(hash), ==, multiblock);
    lat_file_digest_get_bytes(hash, streaming);
    g_assert_cmpmem(one_shot, sizeof(one_shot), streaming, sizeof(streaming));
    return 0;
}
