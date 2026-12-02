/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Copyright by The HDF Group.  All rights reserved.                          *
 * This file is part of vol-stream.  See the LICENSE file at the root of the   *
 * source distribution, or https://www.hdfgroup.org/licenses.                  *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * Automatic step boundaries: H5VL_stream_config_t.step_boundary.
 *
 * An application that never calls the step API streams as it is. With
 * "close", a step opens when the file is created and commits at H5Fclose();
 * with "flush", every H5Fflush() on the file is also a boundary. Checked by
 * opening the result natively: each step is a /step/<n>/ group holding that
 * step's values, nothing landed unstreamed at the root, and an empty step
 * (a flush with nothing new, or the close after the last flush) is not
 * published. The explicit step calls are refused in these modes, the
 * VOL_STREAM_STEP_BOUNDARY variable overrides the FAPL, the string form
 * round-trips, and the default stays explicit.
 *
 * No transport needed.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hdf5.h"
#include "H5VLstream.h"

#define N     8
#define FNAME "t_step_boundary.h5"

static int nerrors = 0;

#define CHECK(cond, ...)                                                                                      \
    do {                                                                                                      \
        if (cond)                                                                                             \
            printf("  ok    " __VA_ARGS__);                                                                   \
        else {                                                                                                \
            printf("  FAIL  " __VA_ARGS__);                                                                   \
            nerrors++;                                                                                        \
        }                                                                                                     \
        printf("\n");                                                                                         \
    } while (0)

/* A FAPL using the connector with the given mode; -1 leaves it unset. */
static hid_t
stream_fapl(int boundary)
{
    H5VL_stream_config_t cfg;
    hid_t                fapl = H5Pcreate(H5P_FILE_ACCESS);

    H5VL_stream_config_init(&cfg);
    cfg.step_boundary = boundary;
    if (H5Pset_fapl_stream(fapl, &cfg) < 0) {
        H5Pclose(fapl);
        return H5I_INVALID_HID;
    }
    return fapl;
}

static void
fill(int *buf, int base)
{
    int i;

    for (i = 0; i < N; i++)
        buf[i] = base + i;
}

/* Does path exist in the file, opened natively? */
static int
native_exists(const char *path)
{
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS), fid;
    htri_t ret = 0;

    H5Pset_vol(fapl, H5VL_NATIVE, NULL);
    if ((fid = H5Fopen(FNAME, H5F_ACC_RDONLY, fapl)) >= 0) {
        H5E_BEGIN_TRY
        {
            /* H5Lexists() on a path whose parent is missing fails rather
             * than answering false; either way it is not there. */
            ret = H5Lexists(fid, path, H5P_DEFAULT);
        }
        H5E_END_TRY
        H5Fclose(fid);
    }
    H5Pclose(fapl);
    return ret > 0;
}

/* Does the dataset at path hold base, base+1, ...? Read natively. */
static int
native_values(const char *path, int base)
{
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS), fid, ds;
    int   buf[N], want[N], ok = 0;

    H5Pset_vol(fapl, H5VL_NATIVE, NULL);
    if ((fid = H5Fopen(FNAME, H5F_ACC_RDONLY, fapl)) >= 0) {
        H5E_BEGIN_TRY
        {
            ds = H5Dopen2(fid, path, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ds >= 0) {
            fill(want, base);
            ok = H5Dread(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf) >= 0 &&
                 memcmp(buf, want, sizeof(buf)) == 0;
            H5Dclose(ds);
        }
        H5Fclose(fid);
    }
    H5Pclose(fapl);
    return ok;
}

/* Create the file with fapl, write "d" from base, and return the open file
 * and dataset. */
static int
create_and_write(hid_t fapl, int base, hid_t *fid, hid_t *ds)
{
    hsize_t dims[1] = {N};
    hid_t   sp;
    int     buf[N];

    if ((*fid = H5Fcreate(FNAME, H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) < 0)
        return -1;
    sp  = H5Screate_simple(1, dims, NULL);
    *ds = H5Dcreate2(*fid, "d", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    H5Sclose(sp);
    if (*ds < 0)
        return -1;
    fill(buf, base);
    return H5Dwrite(*ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf) < 0 ? -1 : 0;
}

static void
test_close(void)
{
    hid_t fapl, fid, ds;
    herr_t rb, re;

    printf("step_boundary=close\n");
    fapl = stream_fapl(H5VL_STREAM_STEP_BOUNDARY_CLOSE);
    CHECK(fapl >= 0, "H5Pset_fapl_stream() takes step_boundary=close");
    CHECK(create_and_write(fapl, 100, &fid, &ds) == 0, "create and write with no step calls");

    H5E_BEGIN_TRY
    {
        rb = H5Fbegin_step(fid, 0, NULL, 0);
        re = H5Fend_step(fid);
    }
    H5E_END_TRY
    CHECK(rb < 0, "H5Fbegin_step() is refused: the connector opens steps itself");
    CHECK(re < 0, "H5Fend_step() is refused: the close commits the step");

    H5Dclose(ds);
    CHECK(H5Fclose(fid) >= 0, "H5Fclose() commits the step");
    H5Pclose(fapl);

    CHECK(native_values("/step/0/d", 100), "/step/0/d holds the values written");
    CHECK(!native_exists("/step/1"), "exactly one step: no /step/1");
    CHECK(!native_exists("/d"), "nothing written unstreamed at the root");
}

static void
test_flush(void)
{
    hid_t fapl, fid, ds;
    int   buf[N];

    printf("step_boundary=flush\n");
    fapl = stream_fapl(H5VL_STREAM_STEP_BOUNDARY_FLUSH);
    CHECK(fapl >= 0, "H5Pset_fapl_stream() takes step_boundary=flush");
    CHECK(create_and_write(fapl, 200, &fid, &ds) == 0, "create and write the first step's values");
    CHECK(H5Fflush(fid, H5F_SCOPE_GLOBAL) >= 0, "H5Fflush() commits step 0");
    CHECK(H5Fflush(fid, H5F_SCOPE_GLOBAL) >= 0, "a second H5Fflush() with nothing new succeeds");

    fill(buf, 300);
    CHECK(H5Dwrite(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf) >= 0,
          "rewrite the dataset through the same handle");
    CHECK(H5Dflush(ds) >= 0, "H5Dflush() on the dataset is not a boundary");
    CHECK(H5Fflush(fid, H5F_SCOPE_GLOBAL) >= 0, "H5Fflush() commits step 1");
    H5Dclose(ds);
    CHECK(H5Fclose(fid) >= 0, "H5Fclose() after the last flush");
    H5Pclose(fapl);

    CHECK(native_values("/step/0/d", 200), "/step/0/d holds the first values");
    CHECK(native_values("/step/1/d", 300), "/step/1/d holds the rewritten values");
    CHECK(!native_exists("/step/2"), "the empty flush and the close publish no step: no /step/2");
    CHECK(!native_exists("/d"), "nothing written unstreamed at the root");
}

static void
test_env_override(void)
{
    hid_t fapl, fid, ds;

    printf("VOL_STREAM_STEP_BOUNDARY overrides the FAPL\n");
    setenv("VOL_STREAM_STEP_BOUNDARY", "close", 1);
    fapl = stream_fapl(-1);
    CHECK(create_and_write(fapl, 400, &fid, &ds) == 0, "create and write with an unset FAPL mode");
    H5Dclose(ds);
    H5Fclose(fid);
    H5Pclose(fapl);
    unsetenv("VOL_STREAM_STEP_BOUNDARY");

    CHECK(native_values("/step/0/d", 400), "the variable made the close a step boundary");
    CHECK(!native_exists("/d"), "nothing written unstreamed at the root");
}

static void
test_default_explicit(void)
{
    hid_t fapl, fid, ds;

    printf("the default stays explicit\n");
    fapl = stream_fapl(-1);
    CHECK(create_and_write(fapl, 500, &fid, &ds) == 0, "create and write outside any step");
    H5Dclose(ds);
    H5Fclose(fid);
    H5Pclose(fapl);

    CHECK(native_values("/d", 500), "a write outside a step goes to the file as written");
    CHECK(!native_exists("/step/0"), "and no step is published");
}

static void
test_string_form(void)
{
    hid_t vol_id = H5VL_stream_register();
    void *info   = NULL;
    char *str    = NULL;
    int   r;

    printf("the HDF5_VOL_CONNECTOR string form\n");
    CHECK(H5VLconnector_str_to_info("under_vol=0;under_info={};step_boundary=flush", vol_id, &info) >= 0 &&
              info,
          "step_boundary=flush parses");
    if (info && H5VLconnector_info_to_str(info, vol_id, &str) >= 0 && str) {
        CHECK(strstr(str, "step_boundary=flush") != NULL, "and prints back: %s", str);
        H5free_memory(str);
    }
    if (info)
        H5VLfree_connector_info(vol_id, info);

    info = NULL;
    H5E_BEGIN_TRY
    {
        r = H5VLconnector_str_to_info("under_vol=0;under_info={};step_boundary=sometimes", vol_id, &info);
    }
    H5E_END_TRY
    CHECK(r < 0, "an unknown step_boundary value is rejected");
    if (r >= 0 && info)
        H5VLfree_connector_info(vol_id, info);
}

int
main(void)
{
    printf("vol-stream automatic step boundaries\n");

    test_close();
    test_flush();
    test_env_override();
    test_default_explicit();
    test_string_form();

    unlink(FNAME);
    if (nerrors)
        printf("\n%d failure(s)\n", nerrors);
    else
        printf("\nall passed\n");
    return nerrors ? 1 : 0;
}
