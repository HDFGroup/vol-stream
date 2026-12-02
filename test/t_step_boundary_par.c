/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Copyright by The HDF Group.  All rights reserved.                          *
 * This file is part of vol-stream.  See the LICENSE file at the root of the   *
 * source distribution, or https://www.hdfgroup.org/licenses.                  *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * Automatic step boundaries with a parallel writer: step_boundary=flush over
 * MPI, no step calls anywhere.
 *
 * Step 0: every rank writes its own slab of one dataset, and H5Fflush()
 * commits it. Step 1: only rank 0 rewrites its slab, so the other ranks have
 * nothing pending -- but end_step() is collective, so they must commit with
 * it, not drop their (empty) share of the step. Then a flush where no rank
 * wrote anything, which must publish no step at all. Getting that agreement
 * wrong is a hang, not wrong data, which is why ctest's timeout for this test
 * is tight.
 *
 * No transport needed. Run with any rank count.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mpi.h>

#include "hdf5.h"
#include "H5VLstream.h"

#define N     4
#define FNAME "t_step_boundary_par.h5"

static int nerrors = 0;
static int mpi_rank, mpi_size;

#define CHECK(cond, ...)                                                                                      \
    do {                                                                                                      \
        if (cond) {                                                                                           \
            if (mpi_rank == 0)                                                                                \
                printf("  ok    " __VA_ARGS__);                                                               \
        }                                                                                                     \
        else {                                                                                                \
            printf("  FAIL  [rank %d] ", mpi_rank);                                                           \
            printf(__VA_ARGS__);                                                                              \
            nerrors++;                                                                                        \
        }                                                                                                     \
        if (cond ? mpi_rank == 0 : 1)                                                                         \
            printf("\n");                                                                                     \
    } while (0)

/* Write this rank's slab of ds, values base + global index. */
static herr_t
write_slab(hid_t ds, int base)
{
    hsize_t start[1] = {(hsize_t)mpi_rank * N}, count[1] = {N};
    hid_t   fsp = H5Dget_space(ds), msp = H5Screate_simple(1, count, NULL);
    int     buf[N], i;
    herr_t  ret;

    for (i = 0; i < N; i++)
        buf[i] = base + mpi_rank * N + i;
    H5Sselect_hyperslab(fsp, H5S_SELECT_SET, start, NULL, count, NULL);
    ret = H5Dwrite(ds, H5T_NATIVE_INT, msp, fsp, H5P_DEFAULT, buf);
    H5Sclose(msp);
    H5Sclose(fsp);
    return ret;
}

/* Rank 0, after every rank has closed: read path natively and compare the
 * slabs [first, last] against base + global index. */
static int
native_slabs(const char *path, int base, int first, int last)
{
    hid_t   fapl = H5Pcreate(H5P_FILE_ACCESS), fid, ds = H5I_INVALID_HID;
    int    *buf  = (int *)malloc((size_t)mpi_size * N * sizeof(int));
    int     ok   = 0, i;

    H5Pset_vol(fapl, H5VL_NATIVE, NULL);
    if (buf && (fid = H5Fopen(FNAME, H5F_ACC_RDONLY, fapl)) >= 0) {
        H5E_BEGIN_TRY
        {
            ds = H5Dopen2(fid, path, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ds >= 0 && H5Dread(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf) >= 0) {
            ok = 1;
            for (i = first * N; i < (last + 1) * N; i++)
                if (buf[i] != base + i)
                    ok = 0;
        }
        if (ds >= 0)
            H5Dclose(ds);
        H5Fclose(fid);
    }
    free(buf);
    H5Pclose(fapl);
    return ok;
}

static int
native_exists(const char *path)
{
    hid_t  fapl = H5Pcreate(H5P_FILE_ACCESS), fid;
    htri_t ret  = 0;

    H5Pset_vol(fapl, H5VL_NATIVE, NULL);
    if ((fid = H5Fopen(FNAME, H5F_ACC_RDONLY, fapl)) >= 0) {
        H5E_BEGIN_TRY
        {
            ret = H5Lexists(fid, path, H5P_DEFAULT);
        }
        H5E_END_TRY
        H5Fclose(fid);
    }
    H5Pclose(fapl);
    return ret > 0;
}

int
main(int argc, char **argv)
{
    H5VL_stream_config_t cfg;
    hid_t                fapl, fid, sp, ds;
    hsize_t              dims[1];
    int                  total = 0;

    MPI_Init(&argc, &argv);
    MPI_Comm_rank(MPI_COMM_WORLD, &mpi_rank);
    MPI_Comm_size(MPI_COMM_WORLD, &mpi_size);
    if (mpi_rank == 0)
        printf("vol-stream automatic step boundaries, %d writer ranks\n", mpi_size);

    H5VL_stream_config_init(&cfg);
    cfg.step_boundary = H5VL_STREAM_STEP_BOUNDARY_FLUSH;
    fapl              = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_stream(fapl, &cfg) >= 0 && H5Pset_fapl_mpio(fapl, MPI_COMM_WORLD, MPI_INFO_NULL) >= 0,
          "a FAPL with step_boundary=flush over MPI-IO");

    fid     = H5Fcreate(FNAME, H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    dims[0] = (hsize_t)mpi_size * N;
    sp      = H5Screate_simple(1, dims, NULL);
    ds      = H5Dcreate2(fid, "d", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    H5Sclose(sp);
    CHECK(fid >= 0 && ds >= 0, "create the file and a dataset with no step calls");

    CHECK(write_slab(ds, 1000) >= 0, "every rank writes its slab");
    CHECK(H5Fflush(fid, H5F_SCOPE_GLOBAL) >= 0, "H5Fflush() commits step 0");

    if (mpi_rank == 0)
        CHECK(write_slab(ds, 2000) >= 0, "rank 0 alone rewrites its slab");
    CHECK(H5Fflush(fid, H5F_SCOPE_GLOBAL) >= 0, "H5Fflush() commits step 1 on every rank");
    CHECK(H5Fflush(fid, H5F_SCOPE_GLOBAL) >= 0, "H5Fflush() with nothing written anywhere");

    H5Dclose(ds);
    CHECK(H5Fclose(fid) >= 0, "H5Fclose()");
    H5Pclose(fapl);
    MPI_Barrier(MPI_COMM_WORLD);

    if (mpi_rank == 0) {
        CHECK(native_slabs("/step/0/d", 1000, 0, mpi_size - 1), "/step/0/d holds every rank's slab");
        CHECK(native_slabs("/step/1/d", 2000, 0, 0), "/step/1/d holds rank 0's rewrite");
        CHECK(!native_exists("/step/2"), "the empty flush and the close publish no step");
        CHECK(!native_exists("/d"), "nothing written unstreamed at the root");
        unlink(FNAME);
    }

    MPI_Allreduce(&nerrors, &total, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
    if (mpi_rank == 0)
        printf(total ? "\n%d failure(s)\n" : "\nall passed\n", total);
    MPI_Finalize();
    return total ? 1 : 0;
}
