/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Copyright by The HDF Group.                                               *
 * All rights reserved.                                                      *
 *                                                                           *
 * This file is part of vol-stream, and is derived from the HDF5 pass-through *
 * VOL connector (src/H5VLpassthru.c).  The full HDF5 copyright notice,       *
 * including terms governing use, modification, and redistribution, is        *
 * contained in the LICENSE file, which can be found at the root of the       *
 * source code distribution tree, or in https://www.hdfgroup.org/licenses.    *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * Purpose:     This is a "pass through" VOL connector, which forwards each
 *              VOL callback to an underlying connector.
 *
 *              It is designed as an example VOL connector for developers to
 *              use when creating new connectors, especially connectors that
 *              are outside of the HDF5 library.  As such, it should _NOT_
 *              include _any_ private HDF5 header files.  This connector should
 *              therefore only make public HDF5 API calls and use standard C /
 *              POSIX calls.
 *
 *              Note that the HDF5 error stack must be preserved on code paths
 *              that could be invoked when the underlying VOL connector's
 *              callback can fail.
 *
 */

/* Header files needed */
/* Do NOT include private HDF5 files here! */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Public HDF5 file */
#include "hdf5.h"

/* M6: collective step boundaries for a file opened with the MPI-IO VFD.
 * H5_HAVE_PARALLEL is a fact about the HDF5 this connector is built
 * against (set in the public H5pubconf.h, pulled in by hdf5.h above), not
 * a vol-stream build option -- a serial HDF5 build simply never defines it,
 * and every M6 code path below compiles to nothing in that case. */
#ifdef H5_HAVE_PARALLEL
#include "H5FDmpio.h"
#endif

/* This connector's header */
#include "H5VLnative.h"
#include "H5PLextern.h"
#include "H5VLstream.h"

/* Generated from src/vol_stream.fbs by flatcc (see CMakeLists.txt). Pulls in
 * vol_stream_reader.h and flatcc/flatcc_builder.h transitively -- the step
 * manifest schema, and the builder/reader API used to serialize and decode it.
 * vol_stream_verifier.h (M3) adds vs_Step_verify_as_root(), used to validate
 * a manifest read back from durable storage before trusting it -- unlike
 * H5VL__stream_replay_step()'s just-built buffer, a reader's manifest could
 * in principle come from a corrupted or foreign file.
 */
#include "vol_stream_builder.h"
#include "vol_stream_verifier.h"

/* M4: the Mercury/Margo transport. Optional -- see CMakeLists.txt's
 * VOL_STREAM_ENABLE_MERCURY. Without it, begin_step/end_step/file_create/
 * file_open behave exactly as in M2/M3: no step_ready notification, no
 * address sidecar file. */
#ifdef VOL_STREAM_HAVE_MERCURY
#include "tr_mercury.h"
#include <unistd.h> /* usleep() -- bounded retry waiting for a writer's address sidecar file */

/* M7: BAKE-backed Spill queue policy. Needs VOL_STREAM_HAVE_MERCURY (BAKE's
 * provider rides the same margo instance tr_mercury.c already starts) --
 * see CMakeLists.txt's VOL_STREAM_ENABLE_BAKE. Without it, Spill behaves
 * like Discard (see H5VL__stream_apply_queue_policy()'s comment). */
#ifdef VOL_STREAM_HAVE_BAKE
#include "tr_bake.h"
#endif
#endif

/* Pin the VOL class struct version.
 *
 * The connector compiles H5VL_VERSION into its class struct, and a library
 * expecting a different one rejects it at load time -- the failure that broke
 * the ADIOS2 connector when H5VL_VERSION moved. Fail at compile time with a
 * readable message instead, since the load-time error is opaque.
 */
#ifndef H5VL_STREAM_SKIP_VERSION_CHECK
#if H5VL_VERSION < 2 || H5VL_VERSION > 3
#error "vol-stream is tested against H5VL_VERSION 2 and 3. Define H5VL_STREAM_SKIP_VERSION_CHECK to build anyway, and expect to audit the H5VL_class_t layout."
#endif
#endif

/**********/
/* Macros */
/**********/

/* Whether to display log message when callback is invoked */
/* (Uncomment to enable) */
/* #define ENABLE_STREAM_LOGGING */

/************/
/* Typedefs */
/************/

/* Forward declarations: H5VL_stream_pending_entry_t and H5VL_stream_t refer to
 * each other (a pending entry remembers the still-open placeholder wrapper
 * that owns it; a wrapper remembers the file_state it was captured under). */
typedef struct H5VL_stream_t             H5VL_stream_t;
typedef struct H5VL_stream_file_state_t  H5VL_stream_file_state_t;

/* One buffered create/write, captured while a step is open and not yet
 * replayed into the real file. See the M2 architecture note above
 * H5VL_stream_file_optional().
 *
 * kind is a vs_Kind_enum_t (DsetCreate, DsetWrite, or Attr -- M2 populates
 * only these three). type_id/space_id/dcpl_id/dapl_id are live copies held
 * only until end_step encodes and closes them; dcpl_id/dapl_id are
 * H5I_INVALID_HID on a DsetWrite entry, which never has its own DCPL/DAPL.
 */
/* M8.5.1: what the chunk-level zero-copy fast path needs to reach the real,
 * already-filtered dataset replay just wrote. Passed opaquely through
 * tr_mercury.c (which stays HDF5-free and only forwards the pointer) as
 * vs_tr_refilter_fn's native_ctx -- see H5VL__stream_refilter_zero_copy().
 *
 * under_dset/under_vol_id are borrowed: they belong to the replay frame that
 * is still mid-flight, valid only for the duration of the
 * vs_tr_writer_push_data() call they are handed to, and must be neither
 * closed nor retained. The under-VOL object is deliberately carried raw
 * rather than as an hid_t: H5VLwrap_register() would hand back an id that
 * *owns* the object, so releasing it would close the dataset replay itself
 * still owns and later closes (observed as a double-close crash -- the same
 * trap the H5R replay attempt hit). The chunk reads therefore go through the
 * native connector's own optional operations, which take the object
 * directly.
 *
 * write_start/total_elems describe the write being pushed, so the fast path
 * can confirm it covers the whole dataset before serving stored chunk bytes.
 */
typedef struct H5VL_stream_native_chunk_ctx_t {
    void    *under_dset;
    hid_t    under_vol_id;
    uint64_t write_start;
    uint64_t total_elems;
} H5VL_stream_native_chunk_ctx_t;

typedef struct H5VL_stream_pending_entry_t {
    int            kind;
    char          *path;
    hid_t          type_id;
    hid_t          space_id;
    hid_t          dcpl_id;
    hid_t          dapl_id;
    uint8_t       *payload;
    size_t         payload_len;
    H5VL_stream_t *owner_wrapper; /* still-open placeholder handle, or NULL */
} H5VL_stream_pending_entry_t;

/* A path -> array-index map, the lookup side of the three growable arrays
 * keyed by object path (fs->path_index and the two type caches).
 *
 * Those were each a strcmp() scan of a flat array, run once per manifest
 * entry per step, with the arrays holding one element per distinct path in
 * the file. Cost therefore grew as O(steps x paths^2) -- at the step cadence
 * this connector exists for (thousands of steps, hundreds of objects) that
 * becomes the dominant cost of end_step(), and all of it is bookkeeping
 * rather than I/O.
 *
 * The arrays stay authoritative: order carries meaning (path_index's per-path
 * step lists are built in ascending scan order and read from the end), and
 * callers hold indices into them. This only replaces the scan, so it is a
 * pure lookup accelerator with no ownership of its own beyond the key copies.
 *
 * Open addressing with linear probing, power-of-two capacity, grown at 70%
 * load. Deletion is never needed -- entries are only ever added, and the
 * whole map is cleared with its array. */
typedef struct H5VL_stream_pathmap_t {
    char   **keys; /* NULL slot == empty; owned copies */
    size_t  *vals;
    size_t   cap;  /* power of two, 0 until first insert */
    size_t   n;
} H5VL_stream_pathmap_t;

/* M3: one logical id's authoritative (largest / most recent) physical step,
 * built by H5VL__stream_reader_build_index() scanning steps in ascending
 * order and overwriting on each occurrence -- a later restart write always
 * supersedes an earlier one, per dev-plan.md decision #1. */
typedef struct H5VL_stream_logical_map_entry_t {
    uint64_t logical_id;
    uint64_t physical_step;
} H5VL_stream_logical_map_entry_t;

/* M3: every physical step (DsetCreate/Attr entry) that ever existed for one
 * path, ascending. Built in physical-step scan order, so already sorted --
 * H5VL__stream_path_index_resolve() just scans from the end for the largest
 * entry <= the reader's current step. */
typedef struct H5VL_stream_path_steps_t {
    char     *path;      /* matches Entry.path's capture convention exactly,
                           * post H5VL__stream_child_path()'s normalization */
    uint64_t *steps;
    size_t    n_steps;
    size_t    cap_steps;
    int       is_link; /* a link's path (Kind.Link), not an object's */
} H5VL_stream_path_steps_t;

/* A link the stream carries: see H5VL__stream_capture_link(). */
typedef struct H5VL_stream_link_t {
    char *path;   /* the link's logical path */
    char *target; /* the logical path it names */
    char  type;   /* 'h' hard, 's' soft */
} H5VL_stream_link_t;

/* One dataset the /stream overlay covers (or has given up on): see
 * H5VL__stream_overlay_step(). */
typedef struct H5VL_stream_overlay_t {
    char    *path;       /* the dataset's logical path */
    uint64_t first_step; /* the step of its row 0 (fixed shape only) */
    int      dead;       /* not eligible, or its shape changed: no more rows */
    int      growing;    /* [nP, ...] growing along dim 0: a row is a frame, not a step */
    uint64_t frames;     /* growing: rows mapped so far */
} H5VL_stream_overlay_t;

/* M6.5/dictionary caching: the last type_enc (H5Tencode() bytes) sent for a
 * given DsetWrite path, on both the writer side (H5VL__stream_build_
 * manifest(), to decide whether this step's type_enc can be omitted) and
 * the replay side (H5VL__stream_replay_manifest(), to resolve an omitted
 * one back into real bytes). Two independent arrays -- one per role -- both
 * using this same element type; see H5VL__stream_type_cache_lookup()'s
 * comment for why no schema change was needed to carry the "omitted"
 * sentinel. */
typedef struct H5VL_stream_type_cache_entry_t {
    char    *path;
    uint8_t *type_enc;
    size_t   type_enc_len;
} H5VL_stream_type_cache_entry_t;

#ifdef VOL_STREAM_HAVE_MERCURY
/* M10: one path in the schema a writer publishes for live discovery -- see
 * H5VL__stream_publish_schema(). type_enc/space_enc are the bytes that go on
 * the wire; type_id/space_id are copies kept only so the next step can ask
 * "did this actually change?" with H5Tequal()/H5Sextent_equal() instead of
 * re-encoding to find out. Re-encoding every path every step is precisely
 * the O(steps x paths) bookkeeping cost the manifest's own type cache was
 * added to avoid, and a schema is by definition the part that mostly does
 * not change.
 *
 * space_id/space_enc describe the object's *extent* with everything
 * selected, not the selection of whichever write last touched it: a
 * selection belongs to a write, and a consumer reading this wants to know
 * how big the object is so it can build a selection of its own. */
typedef struct H5VL_stream_schema_entry_t {
    char    *path;
    int      kind; /* vs_Kind_enum_t -- Attr is reported as an attribute */
    hid_t    type_id;
    hid_t    space_id;
    uint8_t *type_enc;
    size_t   type_enc_len;
    uint8_t *space_enc;
    size_t   space_enc_len;
} H5VL_stream_schema_entry_t;
#endif

/* One H5VL_stream_request_notify() registration still waiting on a step's
 * completion cell to resolve -- a singly linked list since there is no
 * bound on how many deferred requests from the same step get a callback
 * registered before end_step() runs. */
typedef struct H5VL_stream_step_notify_t {
    H5VL_request_notify_t              cb;
    void                               *ctx;
    struct H5VL_stream_step_notify_t   *next;
} H5VL_stream_step_notify_t;

/* M4: the fate every deferred write/attr-write request issued during one
 * step shares. A step is the unit of atomicity (dev-plan.md's state-machine
 * table: "COMMITTING: Barrier over this step's requests"), so request
 * objects do not track completion per entry -- they share one refcounted
 * cell, created when a step opens and resolved by end_step() once replay
 * finishes (or fails). status: 0 = pending, 1 = succeeded, -1 = failed.
 * notify_list is drained (each callback invoked) by end_step() at the same
 * point status is resolved; any left over when the cell is freed (an
 * unclosed step at file_close(), see H5VL__stream_file_state_decref()) are
 * freed without being invoked -- correct, since that step never committed
 * and never will. */
typedef struct H5VL_stream_step_completion_t {
    unsigned                    refcount;
    int                         status;
    H5VL_stream_step_notify_t  *notify_list;
} H5VL_stream_step_completion_t;

#ifdef VOL_STREAM_HAVE_BAKE
/* M7: one step currently sitting in BAKE rather than fully replayed into the
 * shared file -- see H5VL__stream_spill_step()/H5VL__stream_drain_spill().
 * desc is the string tr_bake.c's vs_bake_spill_write() returned; owned by
 * this entry, freed when the entry is drained or the file closes. size is
 * what vs_bake_spill_write() was given -- vs_bake_spill_read() needs it
 * back verbatim, since the file backend's bake_get_size() is not usable
 * (confirmed against BAKE 0.6.4: returns BAKE_ERR_OP_UNSUPPORTED). */
typedef struct H5VL_stream_spill_entry_t {
    uint64_t physical_step;
    char    *desc;
    uint64_t size;
} H5VL_stream_spill_entry_t;
#endif

/* Step state and the pending-entry buffer for one open file. Refcounted: the
 * file's own wrapper and every dataset/attribute/group/datatype wrapper
 * opened under it borrow this pointer, so it outlives the file wrapper if a
 * child object is still open when the file closes.
 */
struct H5VL_stream_file_state_t {
    unsigned                     refcount;
    H5F_step_status_t            step_state;
    uint64_t                     physical_step; /* next step number to assign */
    uint64_t                    *logical_ids;   /* ids carried by the open step */
    size_t                       n_logical;
    uint64_t                     wall_time_ns;  /* caller-supplied, see H5Fbegin_step */
    H5VL_stream_pending_entry_t *pending;        /* growable array */
    size_t                       n_pending;
    size_t                       cap_pending;
    size_t                       pending_bytes;  /* captured payload in this step, for the
                                                   * VOL_STREAM_MAX_PENDING_BYTES guard -- see
                                                   * H5VL__stream_pending_limit() */

    /* M4: the open step's shared completion cell (NULL outside IN_STEP/
     * COMMITTING), and the transport used to announce a committed step to
     * attached readers. transport is NULL unless the file was opened with
     * the connector's transport enabled (see H5VL__stream_transport_env());
     * a NULL transport makes end_step()'s notification a no-op, so this is
     * fully backward compatible with M0-M3 byte-identity/replay-invariant
     * behavior. */
    H5VL_stream_step_completion_t *current_completion;
#ifdef VOL_STREAM_HAVE_MERCURY
    vs_tr_t *transport;
#endif

    /* M7: writer-side queue policy, opt-in via H5Fset_stream_queue_policy()
     * (queue_policy_set stays 0 otherwise, so H5Fend_step() takes the exact
     * M0-M6 code path -- see H5VL__stream_apply_queue_policy()). spill_bake/
     * pending_spill are lazily created on this file's first Spill-policy
     * eviction; NULL/empty otherwise, even with the policy set, if it never
     * actually triggers. */
    int                          queue_policy_set;
    H5VL_stream_queue_policy_t   queue_policy;
    uint64_t                     reserve_slots;
    int                          warned_parallel_spill; /* H5VL__stream_warn_once() latch */

    /* Step retention, opt-in via H5Fset_stream_retention_policy(). Writer
     * only, and a no-op unless set (retention_set == 0), so the default is
     * the unbounded-history behavior every other section assumes.
     *
     * retain_floor is the lowest physical step still present in the file;
     * everything below it has been unlinked. retain_bytes[i] is the payload
     * byte count of step (retain_floor + i), kept so the max_bytes bound can
     * be evaluated without re-reading manifests. */
    int                          retention_set;
    size_t                       retain_max_steps;
    uint64_t                     retain_max_bytes;
    uint64_t                     retain_floor;
    /* Per-file settings from the FAPL (H5Pset_fapl_stream()); an environment
     * variable that is set overrides each -- see the H5VL__stream_cfg_*()
     * helpers. */
    int                          has_subscribed;     /* a reader's first subscribe has been made */
    int                          flush_after_step;   /* H5Fflush() during the open step: flush at commit */
    char                        *cfg_na;             /* NULL: no transport */
    int                          cfg_stage_payload;  /* -1 default (on) */
    uint64_t                     cfg_max_pending;    /* 0: no limit */
    char                        *cfg_spill_dir;      /* NULL: /tmp */
    unsigned                     cfg_concentration;  /* 0/1: off */
    int64_t                      cfg_bulk_threshold; /* -1: default */
    int                          cfg_overlay;        /* 1: build the /stream overlay */
    int                          cfg_step_boundary;  /* H5VL_STREAM_STEP_BOUNDARY_*; see
                                                      * H5VL__stream_step_boundary() */
    int                          in_auto_step_op;    /* 1 while the connector itself opens or
                                                      * commits a step, so the guard against the
                                                      * explicit calls lets it through */
    struct H5VL_stream_overlay_t *overlay;           /* datasets the overlay covers, or gave up on */
    size_t                       n_overlay, cap_overlay;
    int                          warned_overlay_retention;
    /* Group and root attributes written outside a step ("/entry@NX_class"),
     * which H5Fend_step() folds into the next step's manifest -- see
     * H5VL__stream_fold_group_attrs(). */
    char                       **group_attrs;
    size_t                       n_group_attrs, cap_group_attrs;
    /* "<file>.vsdone": a writer creates it when it closes the stream, a
     * reader checks it -- see H5VL__stream_done_marker_path(). */
    char                        *done_marker;
    /* Links replayed so far (Kind.Link): path -> target. A later step that
     * writes the target gets the link again -- H5VL__stream_fold_links(). */
    struct H5VL_stream_link_t   *links;
    size_t                       n_links, cap_links;
    uint64_t                    *retain_bytes;
    size_t                       n_retain;
    size_t                       cap_retain;
#ifdef VOL_STREAM_HAVE_BAKE
    vs_bake_t                   *spill_bake;
    char                         *spill_dir;
    H5VL_stream_spill_entry_t   *pending_spill; /* growable array, oldest first */
    size_t                        n_pending_spill;
    size_t                        cap_pending_spill;
#endif

    /* M6: set when this file was opened with H5Pset_fapl_mpio(), i.e. a
     * parallel writer/reader over the given communicator. comm is this
     * connector's own duplicate (H5Pget_fapl_mpio() itself already hands
     * back a fresh duplicate -- see H5VL__stream_transport_na()-adjacent
     * comment in file_create()/file_open()), freed in
     * H5VL__stream_file_state_decref(). has_comm is checked instead of
     * comparing against MPI_COMM_NULL so this struct needs no MPI type at
     * all in a serial build (see H5_HAVE_PARALLEL note at the top of this
     * file). begin_step()/end_step() collective-barrier around the step
     * boundary; the replay itself needs no other change -- see
     * H5VL__stream_replay_step()'s M6 comment for why. */
#ifdef H5_HAVE_PARALLEL
    MPI_Comm comm;
    int      has_comm;
    int      mpi_rank;
    int      mpi_size;
#endif

    /* M3: reader state. under_object/under_vol_id (on H5VL_stream_t) belong
     * to whatever object a given wrapper wraps; file_under_object/
     * file_under_vol_id are always the FILE's own, so a wrapper several
     * levels deep can still route an absolute "/step/<k>/<path>" open
     * through the file root rather than through some other resolved
     * object's under_object -- see the M3 plan's "Critical finding #1". Set
     * once at file_create()/file_open() time, never reassigned. */
    /* BORROWED, not owned: this is the file wrapper's own under_object, and
     * the file wrapper is what closes it. Every path below therefore has to
     * go through H5VL__stream_file_under() rather than reading the field
     * directly -- see that function for the lifetime rule and how it used to
     * be violated. */
    void  *file_under_object;
    hid_t  file_under_vol_id;
    int    file_under_closed; /* set once the file wrapper has closed it */

    unsigned is_reader;      /* set at file_open() from flags */
    int      index_built;    /* built lazily, on first reader begin_step */
    uint64_t current_step;   /* valid once step_state == H5F_STEP_READING */

    size_t     n_steps_total;      /* physical steps are always 0..n-1, contiguous */
    uint64_t **step_logical_ids;   /* [p] -> malloc'd array, n_logical_per_step[p] entries */
    size_t    *n_logical_per_step;

    H5VL_stream_logical_map_entry_t *logical_map; /* sorted ascending by logical_id after build */
    size_t                           n_logical_map;
    size_t                           cap_logical_map;

    H5VL_stream_path_steps_t *path_index;
    size_t                     n_path_index;
    size_t                     cap_path_index;
    H5VL_stream_pathmap_t      path_index_map; /* path -> index into path_index */

    /* Dictionary caching for DsetWrite's type_enc, see H5VL__stream_type_
     * cache_entry_t's comment. write_type_cache is consulted/updated by
     * H5VL__stream_build_manifest() (the writer role); replay_type_cache by
     * H5VL__stream_replay_manifest() (immediately after, same process, same
     * step -- see that function's own comment on why "reader" here does not
     * mean a separate process). Both are empty/unused unless a DsetWrite
     * ever runs, so this has no cost for files that never write. */
    H5VL_stream_type_cache_entry_t *write_type_cache;
    size_t                           n_write_type_cache;
    size_t                           cap_write_type_cache;
    H5VL_stream_pathmap_t            write_type_map;
    H5VL_stream_type_cache_entry_t *replay_type_cache;
    size_t                           n_replay_type_cache;
    size_t                           cap_replay_type_cache;
    H5VL_stream_pathmap_t            replay_type_map;

#ifdef VOL_STREAM_HAVE_MERCURY
    /* M10, writer side: what this stream currently carries, republished to
     * the transport by H5Fend_step() only when schema_dirty says a step
     * actually changed it (a new path, a new type, a resized extent). A
     * steady stream rewriting the same objects therefore publishes once and
     * pays nothing per step after that. Empty on a reader, and on any writer
     * with no transport. */
    H5VL_stream_schema_entry_t *schema;
    size_t                       n_schema;
    size_t                       cap_schema;
    H5VL_stream_pathmap_t        schema_map;
    int                          schema_dirty;
#endif
};

/* Whether a wrapped object is a real, opened/created underlying object, a
 * bookkeeping placeholder standing in for a create+write deferred into the
 * pending step manifest, or (M3) a reader-mode virtual group. H5VL_STREAM_OBJ_LIVE
 * is 0, the calloc() default, so every object not explicitly made something
 * else is correctly LIVE. */
typedef enum H5VL_stream_obj_state_t {
    H5VL_STREAM_OBJ_LIVE               = 0,
    H5VL_STREAM_OBJ_PLACEHOLDER        = 1,
    H5VL_STREAM_OBJ_READER_VIRTUAL     = 2, /* M3: reader-mode group wrapper -- path/
                                              * file_state bookkeeping only, no single
                                              * underlying object exists. See
                                              * H5VL_stream_group_open(). */
    H5VL_STREAM_OBJ_DEFERRED_REQUEST   = 3  /* M4: a request object returned by a
                                              * dataset/attribute write captured
                                              * into the current step. Carries no
                                              * under_object of its own -- see
                                              * deferred_completion below. */
} H5VL_stream_obj_state_t;

/* The pass through VOL info object */
struct H5VL_stream_t {
    hid_t under_vol_id; /* ID for underlying VOL connector */
    void *under_object; /* Info object for underlying VOL connector; NULL while
                          * obj_state == H5VL_STREAM_OBJ_PLACEHOLDER */

    /* M2 step-capture bookkeeping. file_state is borrowed and refcounted (see
     * H5VL__stream_file_state_incref/decref); path is this object's absolute
     * path from the file root ("" for the file itself), or NULL when it
     * cannot be resolved (BY_NAME/BY_IDX/BY_TOKEN entry points, object_open,
     * wrap_object) -- capture is simply skipped for those, never incorrect.
     */
    H5VL_stream_file_state_t *file_state;
    char                     *path;
    H5VL_stream_obj_state_t   obj_state;
    size_t                    pending_index; /* valid only when obj_state ==
                                               * H5VL_STREAM_OBJ_PLACEHOLDER */
    int                       is_dataset;    /* a dataset placeholder -- see
                                               * H5VL_stream_get_object() */
    H5VL_stream_step_completion_t *deferred_completion; /* valid only when obj_state ==
                                                           * H5VL_STREAM_OBJ_DEFERRED_REQUEST;
                                                           * a reference this request object
                                                           * owns, dropped in request_free()/
                                                           * on resolution. */

    /* A deferred H5Dset_extent() on a LIVE dataset captured into an open
     * step -- see H5VL_stream_dataset_specific()'s SET_EXTENT handling.
     * H5I_INVALID_HID unless set. Once set, stays set (replaced by a later
     * resize, never cleared back to "unset") for this handle's whole
     * lifetime: the real under_object is never actually resized (doing so
     * would silently mutate an earlier step's already-committed storage --
     * under_object is not "the dataset" in any current sense once a
     * placeholder has materialized), so this override is the only place
     * the new extent exists until the next captured write bakes it into a
     * manifest entry. Consulted by H5VL_stream_dataset_get()'s GET_SPACE
     * (so H5Dget_space() reflects the resize, matching plain HDF5's
     * contract) and H5VL__stream_step_create_index() (so a later step's
     * own synthesized copy is created at the new size, not the old one). */
    hid_t pending_resize_space;
} /* H5VL_stream_t -- see forward-declared typedef above */;

/* The pass through VOL wrapper context */
typedef struct H5VL_stream_wrap_ctx_t {
    hid_t under_vol_id;   /* VOL ID for under VOL */
    void *under_wrap_ctx; /* Object wrapping context for under VOL */
} H5VL_stream_wrap_ctx_t;

/********************* */
/* Function prototypes */
/********************* */

/* Helper routines */
static H5VL_stream_t *H5VL_stream_new_obj(void *under_obj, hid_t under_vol_id);
static herr_t               H5VL_stream_free_obj(H5VL_stream_t *obj);

/* M2: step-capture helpers */
static H5VL_stream_file_state_t *H5VL__stream_file_state_new(void);
static void  H5VL__stream_file_state_incref(H5VL_stream_file_state_t *fs);
static void  H5VL__stream_file_state_decref(H5VL_stream_file_state_t *fs);
static void  H5VL__stream_pending_entry_clear(H5VL_stream_pending_entry_t *e);
static void  H5VL__stream_pending_discard_all(H5VL_stream_file_state_t *fs);
static char *H5VL__stream_child_path(const char *parent_path, const char *name);
static char *H5VL__stream_attr_path(const char *parent_path, const char *name);
static char *H5VL__stream_abs_path(const char *base, const char *name);
static void  H5VL__stream_note_group_attr(const struct H5VL_stream_t *o, const H5VL_loc_params_t *loc_params,
                                          const char *name);
static void  H5VL__stream_fold_group_attrs(H5VL_stream_file_state_t *fs);
static const char *H5VL__stream_step_boundary_name(int boundary);
static int         H5VL__stream_step_boundary_parse(const char *s);
static int         H5VL__stream_step_boundary(const H5VL_stream_file_state_t *fs);
static herr_t      H5VL__stream_auto_begin(struct H5VL_stream_t *file);
static herr_t      H5VL__stream_auto_end(struct H5VL_stream_t *file);
static herr_t H5VL__stream_file_optional_impl(void *file, H5VL_optional_args_t *args, hid_t dxpl_id,
                                              void **req);
static void  H5VL__stream_fold_links(H5VL_stream_file_state_t *fs);
static size_t H5VL__stream_vds_escape(char *out, size_t out_len, const char *path);
static void  *H5VL__stream_replay_alias_dataset(struct H5VL_stream_t *file_obj, const char *parent_path,
                                                const char *full_parent, uint64_t physical_step);
static H5VL_stream_t *H5VL__stream_new_child_obj(void *under_obj, hid_t under_vol_id,
                             H5VL_stream_file_state_t *file_state, const char *parent_path,
                             const char *name);
static size_t H5VL__stream_pending_append(H5VL_stream_file_state_t *fs,
                             const H5VL_stream_pending_entry_t *entry);
static hid_t  H5VL__stream_resolve_space(hid_t space_id, hid_t fallback_space_id);
/* What H5VL__stream_vl_*() below can handle, decided once by
 * H5VL__stream_type_vl_kind() and then passed around. */
#define H5VL_STREAM_VL_NONE 0 /* not variable-length at all                  */
#define H5VL_STREAM_VL_SEQ  1 /* H5T_VLEN of a fixed-size base type (hvl_t)  */
#define H5VL_STREAM_VL_STR  2 /* variable-length string (char *)             */

static htri_t H5VL__stream_type_unsafe_to_capture(hid_t type_id);
static int    H5VL__stream_type_vl_kind(hid_t type_id);
/* Path -> array-index map backing the three path-keyed arrays; see the
 * H5VL_stream_pathmap_t typedef. Declared here because file_state_decref()
 * and the type caches both use it well before its definition. */
static herr_t H5VL__stream_pathmap_find(const H5VL_stream_pathmap_t *m, const char *key, size_t *out_index);
static herr_t H5VL__stream_pathmap_set(H5VL_stream_pathmap_t *m, const char *key, size_t index);
static void   H5VL__stream_pathmap_clear(H5VL_stream_pathmap_t *m);

static const uint8_t *H5VL__stream_type_cache_lookup(H5VL_stream_type_cache_entry_t *arr,
                             H5VL_stream_pathmap_t *map, const char *path, size_t *out_len);
static herr_t H5VL__stream_type_cache_upsert(H5VL_stream_type_cache_entry_t **arr, size_t *n, size_t *cap,
                             H5VL_stream_pathmap_t *map, const char *path, const uint8_t *type_enc,
                             size_t type_enc_len);
static void   H5VL__stream_type_cache_clear(H5VL_stream_type_cache_entry_t *arr, size_t n);
static herr_t H5VL__stream_build_manifest(H5VL_stream_file_state_t *fs, uint8_t **out_manifest_buf,
                             size_t *out_manifest_len, uint8_t **out_payload_buf, size_t *out_payload_len,
                             int want_payload_buf);
static void   H5VL__stream_apply_retention(H5VL_stream_t *file_obj, uint64_t committed_bytes);
static herr_t H5VL__stream_replay_manifest(H5VL_stream_t *file_obj, const uint8_t *manifest_buf,
                             size_t manifest_len, const uint8_t *payload_buf,
                             H5VL_stream_pending_entry_t *pending_for_wiring, size_t n_pending_for_wiring);
static herr_t H5VL__stream_carry_forward_resized(H5VL_stream_t *file_obj, vs_Entry_vec_t entries,
                             size_t n_entries, void **replay_under, uint64_t physical_step);
static herr_t H5VL__stream_replay_step(H5VL_stream_t *file_obj);
/* M7: queue policy -- see H5VL__stream_apply_queue_policy()'s comment for
 * what each does and why they are safe to call instead of a full replay. */
static herr_t H5VL__stream_discard_step(H5VL_stream_t *file_obj);
#ifdef VOL_STREAM_HAVE_BAKE
static herr_t H5VL__stream_spill_step(H5VL_stream_t *file_obj);
static herr_t H5VL__stream_drain_spill(H5VL_stream_t *file_obj, uint64_t min_acked_step);
#endif
static herr_t H5VL__stream_apply_queue_policy(H5VL_stream_t *file_obj);
#ifdef H5_HAVE_PARALLEL
/* M6.5 concentrator topology: one write "job" gathered by a concentrator,
 * either its own (borrowed straight from fs->pending[], recv_msg/recv_path
 * NULL) or received from a group member (recv_msg/recv_path own the
 * storage type_id/space_id/payload/path point into or were decoded from --
 * see H5VL__stream_recv_entry()). Grouping these by path before issuing
 * any I/O is what lets H5VL__stream_replay_concentrated_writes() open a
 * shared target dataset once instead of once per contributing entry. */
typedef struct H5VL_stream_concentrated_job_t {
    const char *path;
    hid_t       type_id;
    hid_t       space_id;
    const void *payload;
    uint8_t    *recv_msg;  /* NULL for a local (borrowed) entry */
    char       *recv_path; /* NULL for a local (borrowed) entry */
} H5VL_stream_concentrated_job_t;

/* M6.5: heterogeneous per-rank object sets -- see
 * H5VL__stream_replay_step_parallel()'s comment for the full design. */
static herr_t H5VL__stream_build_agg_manifest(H5VL_stream_file_state_t *fs, uint8_t **out_buf,
                             size_t *out_len, uint8_t **out_payload_buf, size_t *out_payload_len);
static herr_t H5VL__stream_merge_agg_manifests(H5VL_stream_file_state_t *fs, uint8_t **bufs, int *lens,
                             uint8_t **payload_bufs, int *payload_lens, int nranks, int my_rank,
                             uint8_t **out_merged_buf, size_t *out_merged_len, uint8_t **out_merged_payload,
                             size_t *out_merged_payload_len, H5VL_stream_pending_entry_t **out_wiring,
                             size_t *out_n_wiring);
static herr_t H5VL__stream_replay_local_writes(H5VL_stream_t *file_obj, uint64_t physical_step);
static herr_t H5VL__stream_replay_step_parallel(H5VL_stream_t *file_obj);
/* M6.5 (concentrator topology): see H5VL__stream_replay_concentrated_writes()'s
 * comment for the design. */
static int    H5VL__stream_concentration_factor(const H5VL_stream_file_state_t *fs);
static herr_t H5VL__stream_write_replica(H5VL_stream_t *file_obj, uint64_t physical_step,
                             const char *rel_path, hid_t type_id, hid_t space_id, const void *payload);
static herr_t H5VL__stream_send_write_entry_to_concentrator(const H5VL_stream_pending_entry_t *pe,
                             int concentrator, MPI_Comm comm);
static herr_t H5VL__stream_recv_entry(int source, MPI_Comm comm, H5VL_stream_concentrated_job_t *job_out);
static herr_t H5VL__stream_job_list_append(H5VL_stream_concentrated_job_t **jobs, size_t *n_jobs,
                             size_t *cap_jobs, const char *path, hid_t type_id, hid_t space_id,
                             const void *payload, uint8_t *recv_msg, char *recv_path);
static herr_t H5VL__stream_replay_concentrated_writes(H5VL_stream_t *file_obj, uint64_t physical_step,
                             int group_size);
#endif

/* M3: reader helpers */
static herr_t H5VL__stream_reader_build_index(H5VL_stream_file_state_t *fs);
static herr_t H5VL__stream_reader_advance(H5VL_stream_file_state_t *fs, int has_target, uint64_t target_step);
static herr_t H5VL__stream_path_index_resolve(H5VL_stream_file_state_t *fs, const char *path,
                             uint64_t current_step, uint64_t *resolved_step);
static char  *H5VL__stream_resolve_physical_path(H5VL_stream_file_state_t *fs, const char *logical_path);
static void  *H5VL__stream_reader_open_dataset(H5VL_stream_t *o, const char *name, hid_t dapl_id,
                             hid_t dxpl_id, void **req);
static void  *H5VL__stream_reader_open_attr(H5VL_stream_t *o, const char *name, hid_t aapl_id,
                             hid_t dxpl_id, void **req);

/* M4: deferred-request and transport helpers */
static H5VL_stream_step_completion_t *H5VL__stream_step_completion_new(void);
static void H5VL__stream_step_completion_incref(H5VL_stream_step_completion_t *c);
static void H5VL__stream_step_completion_decref(H5VL_stream_step_completion_t *c);
static herr_t H5VL__stream_make_deferred_request(H5VL_stream_file_state_t *fs, void **req);
static void H5VL__stream_deferred_request_free(H5VL_stream_t *r);
#ifdef VOL_STREAM_HAVE_MERCURY
static const char *H5VL__stream_transport_na(const H5VL_stream_file_state_t *fs);
static char *H5VL__stream_vsaddr_path(const char *filename);
static void H5VL__stream_transport_start_writer(H5VL_stream_file_state_t *fs, const char *name);
static void H5VL__stream_transport_start_reader(H5VL_stream_file_state_t *fs, const char *name);
static void H5VL__stream_done_marker_write(const H5VL_stream_file_state_t *fs);
/* M8.5 precision: see H5VL__stream_refilter_for_subscriber()'s comment --
 * vs_tr_refilter_fn's implementation, and H5VL__stream_unfilter_pushed_
 * data()'s the reverse operation, used in the get_subscribed_data handler. */
static int H5VL__stream_refilter_for_subscriber(const void *raw_buf, uint64_t elem_size, uint64_t count,
                             const uint8_t *dcpl_enc, uint64_t dcpl_enc_len, const uint8_t *type_enc,
                             uint64_t type_enc_len, const uint8_t *native_dcpl_enc,
                             uint64_t native_dcpl_enc_len, void *native_ctx, void **out_buf,
                             uint64_t *out_len, uint32_t *out_filter_mask);
static int H5VL__stream_convert_for_subscriber(const void *raw_buf, uint64_t count,
                             const uint8_t *src_type_enc, uint64_t src_type_enc_len,
                             const uint8_t *dst_type_enc, uint64_t dst_type_enc_len, void **out_buf,
                             uint64_t *out_elem_size);
static int H5VL__stream_refilter_zero_copy(const void *raw_buf, uint64_t elem_size, uint64_t count,
                             const uint8_t *dcpl_enc, uint64_t dcpl_enc_len, const uint8_t *native_dcpl_enc,
                             uint64_t native_dcpl_enc_len, void *native_ctx, void **out_buf,
                             uint64_t *out_len, uint32_t *out_filter_mask);
static int H5VL__stream_unfilter_pushed_data(const void *filtered_buf, uint64_t filtered_len,
                             const uint8_t *dcpl_enc, uint64_t dcpl_enc_len, const uint8_t *type_enc,
                             uint64_t type_enc_len, uint64_t count, uint32_t filter_mask, void **out_buf,
                             size_t *out_len);
/* M8.5 follow-up: vs_tr_refilter_shape_fn's implementation -- see its
 * comment in tr_mercury.h for why this closes the "always builds a single
 * chunk spanning the pushed run" residual without H5VL__stream_refilter_
 * for_subscriber() itself needing any change. */
static uint64_t H5VL__stream_refilter_shape_for_subscriber(const uint8_t *dcpl_enc, uint64_t dcpl_enc_len,
                             uint64_t count, uint64_t elem_size);
/* M9 predicate pushdown: vs_tr_predicate_fn's implementation -- see
 * H5VL__stream_eval_predicate()'s comment. */
static int H5VL__stream_eval_predicate(const void *raw_buf, uint64_t elem_size, uint64_t count,
                             const uint8_t *pred_enc, uint64_t pred_enc_len, const uint8_t *type_enc,
                             uint64_t type_enc_len, vs_tr_run_t *runs, int max_runs, int *coalesced);
static herr_t H5VL__stream_encode_predicate(H5VL_stream_pred_op_t op, hid_t type_id, const void *value,
                             uint8_t **buf, size_t *len);
/* M8.5 follow-up: vs_tr_selection_fn's implementation -- see
 * H5VL__stream_selection_runs()'s comment. */
static int H5VL__stream_selection_runs(const uint8_t *sub_space_enc, uint64_t sub_space_enc_len,
                             const uint8_t *write_space_enc, uint64_t write_space_enc_len,
                             uint64_t range_start, uint64_t range_count, vs_tr_run_t *runs, int max_runs);
/* M8.5 precision / M9 predicate: a scratch in-memory file this connector builds
 * for itself. See the function's own comment for why it cannot use a bare
 * H5Pcreate(H5P_FILE_ACCESS). */
static hid_t H5VL__stream_scratch_fapl(void);
static void  H5VL__stream_scratch_name(const char *role, char *out, size_t out_len);
/* M10 live schema: the writer half (fold this step's entries into the
 * published schema, encode it, hand it to the transport) and the reader half
 * (turn the received blob back into real ids). See
 * H5VL__stream_publish_schema()'s comment. */
static herr_t H5VL__stream_schema_upsert(H5VL_stream_file_state_t *fs, const H5VL_stream_pending_entry_t *pe);
static herr_t H5VL__stream_encode_schema(H5VL_stream_file_state_t *fs, uint64_t physical_step, uint8_t **buf,
                             size_t *len);
static void   H5VL__stream_publish_schema(H5VL_stream_file_state_t *fs, uint64_t physical_step);
static herr_t H5VL__stream_decode_schema(const uint8_t *blob, size_t len, size_t *out_n,
                             H5F_stream_var_t **out_vars);
static void   H5VL__stream_schema_clear(H5VL_stream_file_state_t *fs);
#endif

/* Flat-run decomposition of a selection. Declared up here rather than beside
 * its definition because three call sites on opposite sides of this file need
 * it: the write path (which splits a write into truthfully-labelled pushes),
 * the subscription path (which narrows a push to a subscriber's own
 * selection), and the capture path (which gathers a write's memory selection
 * into packed bytes -- see H5VL__stream_gather_mem()).
 *
 * Deliberately OUTSIDE the VOL_STREAM_HAVE_MERCURY guard above: the capture
 * path needs it in every build, and only the two push-side callers are
 * transport-specific. While these lived inside the guard, a non-Mercury build
 * compiled H5VL__stream_space_flat_runs()'s definition (which was never
 * guarded) with no declaration and no caller at all. */
#define H5VL_STREAM_MAX_PUSH_RUNS 256

typedef struct H5VL_stream_flat_run_t {
    uint64_t start; /* flat element index of the run's first element */
    uint64_t count; /* elements in the run                          */
} H5VL_stream_flat_run_t;

static int    H5VL__stream_space_flat_runs(hid_t space_id, H5VL_stream_flat_run_t *runs, int max_runs);
static int    H5VL__stream_space_flat_runs_range(hid_t space_id, uint64_t range_start, uint64_t range_end,
                                                 H5VL_stream_flat_run_t *runs, int max_runs);
static int    H5VL__stream_mem_sel_is_packed(hid_t mem_space, size_t n_elem);
static herr_t H5VL__stream_gather_mem(const void *buf, hid_t mem_space, size_t elem_size, size_t n_elem,
                             uint8_t *out);

#ifdef H5_HAVE_PARALLEL
static void H5VL__stream_detect_mpi_comm(H5VL_stream_file_state_t *fs, hid_t fapl_id);
#endif

/* "Management" callbacks */
static herr_t H5VL_stream_init(hid_t vipl_id);
static herr_t H5VL_stream_term(void);

/* VOL info callbacks */
static void  *H5VL_stream_info_copy(const void *info);
static herr_t H5VL_stream_info_cmp(int *cmp_value, const void *info1, const void *info2);
static herr_t H5VL_stream_info_free(void *info);
static herr_t H5VL_stream_info_to_str(const void *info, char **str);
static herr_t H5VL_stream_str_to_info(const char *str, void **info);

/* VOL object wrap / retrieval callbacks */
static void  *H5VL_stream_get_object(const void *obj);
static herr_t H5VL_stream_get_wrap_ctx(const void *obj, void **wrap_ctx);
static void  *H5VL_stream_wrap_object(void *obj, H5I_type_t obj_type, void *wrap_ctx);
static void  *H5VL_stream_unwrap_object(void *obj);
static herr_t H5VL_stream_free_wrap_ctx(void *obj);

/* Attribute callbacks */
static void  *H5VL_stream_attr_create(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                            hid_t type_id, hid_t space_id, hid_t acpl_id, hid_t aapl_id,
                                            hid_t dxpl_id, void **req);
static void  *H5VL_stream_attr_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                          hid_t aapl_id, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_attr_read(void *attr, hid_t mem_type_id, void *buf, hid_t dxpl_id,
                                          void **req);
static herr_t H5VL_stream_attr_write(void *attr, hid_t mem_type_id, const void *buf, hid_t dxpl_id,
                                           void **req);
static herr_t H5VL_stream_attr_get(void *obj, H5VL_attr_get_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_attr_specific(void *obj, const H5VL_loc_params_t *loc_params,
                                              H5VL_attr_specific_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_attr_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id,
                                              void **req);
static herr_t H5VL_stream_attr_close(void *attr, hid_t dxpl_id, void **req);

/* Dataset callbacks */
static void  *H5VL_stream_dataset_create(void *obj, const H5VL_loc_params_t *loc_params,
                                               const char *name, hid_t lcpl_id, hid_t type_id, hid_t space_id,
                                               hid_t dcpl_id, hid_t dapl_id, hid_t dxpl_id, void **req);
static void  *H5VL_stream_dataset_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                             hid_t dapl_id, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_dataset_read(size_t count, void *dset[], hid_t mem_type_id[],
                                             hid_t mem_space_id[], hid_t file_space_id[], hid_t plist_id,
                                             void *buf[], void **req);
static herr_t H5VL_stream_dataset_write(size_t count, void *dset[], hid_t mem_type_id[],
                                              hid_t mem_space_id[], hid_t file_space_id[], hid_t plist_id,
                                              const void *buf[], void **req);
static herr_t H5VL_stream_dataset_get(void *dset, H5VL_dataset_get_args_t *args, hid_t dxpl_id,
                                            void **req);
static herr_t H5VL_stream_dataset_specific(void *obj, H5VL_dataset_specific_args_t *args, hid_t dxpl_id,
                                                 void **req);
static herr_t H5VL_stream_dataset_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id,
                                                 void **req);
static herr_t H5VL_stream_dataset_close(void *dset, hid_t dxpl_id, void **req);

/* Datatype callbacks */
static void *H5VL_stream_datatype_commit(void *obj, const H5VL_loc_params_t *loc_params,
                                               const char *name, hid_t type_id, hid_t lcpl_id, hid_t tcpl_id,
                                               hid_t tapl_id, hid_t dxpl_id, void **req);
static void *H5VL_stream_datatype_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                             hid_t tapl_id, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_datatype_get(void *dt, H5VL_datatype_get_args_t *args, hid_t dxpl_id,
                                             void **req);
static herr_t H5VL_stream_datatype_specific(void *obj, H5VL_datatype_specific_args_t *args,
                                                  hid_t dxpl_id, void **req);
static herr_t H5VL_stream_datatype_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id,
                                                  void **req);
static herr_t H5VL_stream_datatype_close(void *dt, hid_t dxpl_id, void **req);

/* File callbacks */
static void  *H5VL_stream_file_create(const char *name, unsigned flags, hid_t fcpl_id, hid_t fapl_id,
                                            hid_t dxpl_id, void **req);
static void  *H5VL_stream_file_open(const char *name, unsigned flags, hid_t fapl_id, hid_t dxpl_id,
                                          void **req);
static herr_t H5VL_stream_file_get(void *file, H5VL_file_get_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_file_specific(void *file, H5VL_file_specific_args_t *args, hid_t dxpl_id,
                                              void **req);
static herr_t H5VL_stream_file_optional(void *file, H5VL_optional_args_t *args, hid_t dxpl_id,
                                              void **req);
static herr_t H5VL_stream_file_close(void *file, hid_t dxpl_id, void **req);

/* Group callbacks */
static void  *H5VL_stream_group_create(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                             hid_t lcpl_id, hid_t gcpl_id, hid_t gapl_id, hid_t dxpl_id,
                                             void **req);
static void  *H5VL_stream_group_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                           hid_t gapl_id, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_group_get(void *obj, H5VL_group_get_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_group_specific(void *obj, H5VL_group_specific_args_t *args, hid_t dxpl_id,
                                               void **req);
static herr_t H5VL_stream_group_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id,
                                               void **req);
static herr_t H5VL_stream_group_close(void *grp, hid_t dxpl_id, void **req);

/* Link callbacks */
static herr_t H5VL_stream_link_create(H5VL_link_create_args_t *args, void *obj,
                                            const H5VL_loc_params_t *loc_params, hid_t lcpl_id, hid_t lapl_id,
                                            hid_t dxpl_id, void **req);
static herr_t H5VL_stream_link_copy(void *src_obj, const H5VL_loc_params_t *loc_params1, void *dst_obj,
                                          const H5VL_loc_params_t *loc_params2, hid_t lcpl_id, hid_t lapl_id,
                                          hid_t dxpl_id, void **req);
static herr_t H5VL_stream_link_move(void *src_obj, const H5VL_loc_params_t *loc_params1, void *dst_obj,
                                          const H5VL_loc_params_t *loc_params2, hid_t lcpl_id, hid_t lapl_id,
                                          hid_t dxpl_id, void **req);
static herr_t H5VL_stream_link_get(void *obj, const H5VL_loc_params_t *loc_params,
                                         H5VL_link_get_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_link_specific(void *obj, const H5VL_loc_params_t *loc_params,
                                              H5VL_link_specific_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_link_optional(void *obj, const H5VL_loc_params_t *loc_params,
                                              H5VL_optional_args_t *args, hid_t dxpl_id, void **req);

/* Object callbacks */
static void  *H5VL_stream_object_open(void *obj, const H5VL_loc_params_t *loc_params,
                                            H5I_type_t *opened_type, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_object_copy(void *src_obj, const H5VL_loc_params_t *src_loc_params,
                                            const char *src_name, void *dst_obj,
                                            const H5VL_loc_params_t *dst_loc_params, const char *dst_name,
                                            hid_t ocpypl_id, hid_t lcpl_id, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_object_get(void *obj, const H5VL_loc_params_t *loc_params,
                                           H5VL_object_get_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_object_specific(void *obj, const H5VL_loc_params_t *loc_params,
                                                H5VL_object_specific_args_t *args, hid_t dxpl_id, void **req);
static herr_t H5VL_stream_object_optional(void *obj, const H5VL_loc_params_t *loc_params,
                                                H5VL_optional_args_t *args, hid_t dxpl_id, void **req);

/* Container/connector introspection callbacks */
static herr_t H5VL_stream_introspect_get_conn_cls(void *obj, H5VL_get_conn_lvl_t lvl,
                                                        const H5VL_class_t **conn_cls);
static herr_t H5VL_stream_introspect_get_cap_flags(const void *info, uint64_t *cap_flags);
static herr_t H5VL_stream_introspect_opt_query(void *obj, H5VL_subclass_t cls, int opt_type,
                                                     uint64_t *flags);

/* Async request callbacks */
static herr_t H5VL_stream_request_wait(void *req, uint64_t timeout, H5VL_request_status_t *status);
static herr_t H5VL_stream_request_notify(void *obj, H5VL_request_notify_t cb, void *ctx);
static herr_t H5VL_stream_request_cancel(void *req, H5VL_request_status_t *status);
static herr_t H5VL_stream_request_specific(void *req, H5VL_request_specific_args_t *args);
static herr_t H5VL_stream_request_optional(void *req, H5VL_optional_args_t *args);
static herr_t H5VL_stream_request_free(void *req);

/* Blob callbacks */
static herr_t H5VL_stream_blob_put(void *obj, const void *buf, size_t size, void *blob_id, void *ctx);
static herr_t H5VL_stream_blob_get(void *obj, const void *blob_id, void *buf, size_t size, void *ctx);
static herr_t H5VL_stream_blob_specific(void *obj, void *blob_id, H5VL_blob_specific_args_t *args);
static herr_t H5VL_stream_blob_optional(void *obj, void *blob_id, H5VL_optional_args_t *args);

/* Token callbacks */
static herr_t H5VL_stream_token_cmp(void *obj, const H5O_token_t *token1, const H5O_token_t *token2,
                                          int *cmp_value);
static herr_t H5VL_stream_token_to_str(void *obj, H5I_type_t obj_type, const H5O_token_t *token,
                                             char **token_str);
static herr_t H5VL_stream_token_from_str(void *obj, H5I_type_t obj_type, const char *token_str,
                                               H5O_token_t *token);

/* Generic optional callback */
static herr_t H5VL_stream_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id, void **req);

/*******************/
/* Local variables */
/*******************/

/* Connector ID, set by H5VL_stream_register() or by the plugin loader. */
hid_t H5VL_STREAM_g = H5I_INVALID_HID;

/*-------------------------------------------------------------------------
 * Error reporting.
 *
 * Until this existed the connector never pushed a single frame: every failure
 * returned a bare -1, so H5Eprint() after a failed H5Fend_step() showed
 * HDF5's own generic "dataset write failed" frames and nothing about which
 * connector rule was broken or why. The existing H5Eget_current_stack()/
 * H5Eset_current_stack() discipline around quiet probes carefully *preserves*
 * the stack; this is the other half, actually contributing to it.
 *
 * Registered once per process and deliberately never unregistered, for the
 * same reason H5VL__stream_register_op() recovers an already-registered
 * operation instead of unregistering in term(): HDF5's registries outlive any
 * one registration of this connector, and tearing these down on the first
 * close would pull them out from under a registration still using them.
 *-------------------------------------------------------------------------
 */
static hid_t H5VL_stream_err_class_g    = H5I_INVALID_HID;
static hid_t H5VL_stream_err_maj_g      = H5I_INVALID_HID;
static hid_t H5VL_stream_err_step_g     = H5I_INVALID_HID; /* step state machine   */
static hid_t H5VL_stream_err_capture_g  = H5I_INVALID_HID; /* write capture        */
static hid_t H5VL_stream_err_manifest_g = H5I_INVALID_HID; /* encode/decode/replay */
static hid_t H5VL_stream_err_transport_g = H5I_INVALID_HID; /* Mercury/SSG          */

/* Error frames are buffered while a connector callback runs, and pushed as
 * the callback's last action (H5VL__stream_err_end()). The connector does its
 * work through public H5VL*()/H5S*()/H5T*() calls, and every public HDF5 call
 * clears the error stack on entry -- so a frame pushed where a failure is
 * found, and followed by any cleanup call, used to be erased before the
 * caller could see it. Outside a wrapped callback (depth 0) a frame is pushed
 * at once, as before. Not thread-safe, like the rest of the connector. */
#define H5VL_STREAM_MAX_ERR_FRAMES 16

typedef struct H5VL_stream_err_frame_t {
    const char *file;
    const char *func;
    unsigned    line;
    hid_t       minor;
    char        msg[256];
} H5VL_stream_err_frame_t;

static H5VL_stream_err_frame_t H5VL_stream_err_frames_g[H5VL_STREAM_MAX_ERR_FRAMES];
static unsigned                H5VL_stream_err_n_g     = 0;
static unsigned                H5VL_stream_err_depth_g = 0;

static void
H5VL__stream_err_record(const char *file, const char *func, unsigned line, hid_t minor, const char *msg)
{
    H5VL_stream_err_frame_t *f;

    if (H5VL_stream_err_class_g < 0)
        return;
    if (H5VL_stream_err_depth_g == 0) {
        H5Epush2(H5E_DEFAULT, file, func, line, H5VL_stream_err_class_g, H5VL_stream_err_maj_g, minor, "%s",
                 msg);
        return;
    }
    if (H5VL_stream_err_n_g == H5VL_STREAM_MAX_ERR_FRAMES)
        return; /* the first frames are the ones that name the cause */
    f        = &H5VL_stream_err_frames_g[H5VL_stream_err_n_g++];
    f->file  = file;
    f->func  = func;
    f->line  = line;
    f->minor = minor;
    snprintf(f->msg, sizeof(f->msg), "%s", msg);
} /* end H5VL__stream_err_record() */

/* Open a buffering scope; nested scopes share the outermost one's buffer. */
static void
H5VL__stream_err_begin(void)
{
    if (H5VL_stream_err_depth_g++ == 0)
        H5VL_stream_err_n_g = 0;
} /* end H5VL__stream_err_begin() */

/* Close a scope; the outermost pushes everything recorded, in order. */
static void
H5VL__stream_err_end(void)
{
    unsigned i;

    if (H5VL_stream_err_depth_g == 0 || --H5VL_stream_err_depth_g > 0)
        return;
    for (i = 0; i < H5VL_stream_err_n_g; i++) {
        const H5VL_stream_err_frame_t *f = &H5VL_stream_err_frames_g[i];

        H5Epush2(H5E_DEFAULT, f->file, f->func, f->line, H5VL_stream_err_class_g, H5VL_stream_err_maj_g,
                 f->minor, "%s", f->msg);
    }
    H5VL_stream_err_n_g = 0;
} /* end H5VL__stream_err_end() */

/* Record one frame, if the class came up. */
#define H5VL_STREAM_ERR(minor, msg)                                                                          \
    H5VL__stream_err_record(__FILE__, __func__, (unsigned)__LINE__, (minor), (msg))

#define H5VL_STREAM_GOTO_ERR(minor, msg, ret)                                                                \
    do {                                                                                                     \
        H5VL_STREAM_ERR(minor, msg);                                                                         \
        return (ret);                                                                                        \
    } while (0)

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_init_error_class
 *
 * Purpose:     Register the error class and its messages, once. Idempotent:
 *              H5VL_stream_init() runs on every registration of the
 *              connector, and re-registering would leak a fresh class each
 *              time.
 *
 *              Failure here is deliberately not fatal to init -- a connector
 *              that cannot report errors nicely is still a working connector,
 *              and every H5VL_STREAM_ERR() site checks the class first.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_init_error_class(void)
{
    if (H5VL_stream_err_class_g >= 0)
        return;

    if ((H5VL_stream_err_class_g = H5Eregister_class(H5VL_STREAM_NAME, H5VL_STREAM_NAME, "0.0.1")) < 0) {
        H5VL_stream_err_class_g = H5I_INVALID_HID;
        return;
    }

    H5VL_stream_err_maj_g = H5Ecreate_msg(H5VL_stream_err_class_g, H5E_MAJOR, "vol-stream connector");
    H5VL_stream_err_step_g =
        H5Ecreate_msg(H5VL_stream_err_class_g, H5E_MINOR, "step state");
    H5VL_stream_err_capture_g =
        H5Ecreate_msg(H5VL_stream_err_class_g, H5E_MINOR, "write capture");
    H5VL_stream_err_manifest_g =
        H5Ecreate_msg(H5VL_stream_err_class_g, H5E_MINOR, "step manifest");
    H5VL_stream_err_transport_g =
        H5Ecreate_msg(H5VL_stream_err_class_g, H5E_MINOR, "transport");
} /* end H5VL__stream_init_error_class() */

/* Values assigned by H5VLregister_opt_operation() during init.  H5I_INVALID_HID
 * is not meaningful for an int op value, so -1 marks "not yet registered".
 */
static int H5VL_stream_op_begin_step         = -1;
static int H5VL_stream_op_end_step           = -1;
static int H5VL_stream_op_step_status        = -1;
static int H5VL_stream_op_subscribe          = -1;
static int H5VL_stream_op_begin_logical_step = -1;
static int H5VL_stream_op_get_logical_steps  = -1;
static int H5VL_stream_op_wait_step_ready    = -1;
static int H5VL_stream_op_set_queue_policy   = -1;
static int H5VL_stream_op_get_subscribed_data = -1;
static int H5VL_stream_op_subscribe_predicate = -1;
static int H5VL_stream_op_wait_subscribers    = -1;
static int H5VL_stream_op_set_retention       = -1;
static int H5VL_stream_op_subscribe_type      = -1;
static int H5VL_stream_op_get_stream_schema  = -1;
static int H5VL_stream_op_get_bytes_pushed   = -1;
static int H5VL_stream_op_ack_step           = -1;

/* Argument structs for the step operations. */
typedef struct H5VL_stream_args_begin_step_t {
    size_t          n_logical;
    const uint64_t *logical_ids;
    uint64_t        wall_time_ns;
} H5VL_stream_args_begin_step_t;

typedef struct H5VL_stream_args_step_status_t {
    H5F_step_status_t *status;
} H5VL_stream_args_step_status_t;

typedef struct H5VL_stream_args_subscribe_t {
    size_t              count;
    const char *const  *paths;
    const hid_t        *spaces;
    const hid_t        *plists;
    uint64_t            start_step; /* H5Fsubscribe_from(); UINT64_MAX for H5Fsubscribe() */
} H5VL_stream_args_subscribe_t;

/* M9 */
typedef struct H5VL_stream_args_subscribe_predicate_t {
    const char           *path;
    H5VL_stream_pred_op_t op;
    hid_t                 type_id;
    const void           *value;
} H5VL_stream_args_subscribe_predicate_t;

/* M3 */
typedef struct H5VL_stream_args_begin_logical_step_t {
    uint64_t logical_id;
} H5VL_stream_args_begin_logical_step_t;

typedef struct H5VL_stream_args_get_logical_steps_t {
    size_t   *n_logical;   /* INOUT, two-call size-then-fill idiom */
    uint64_t *logical_ids; /* OUT; NULL on the size-query call */
} H5VL_stream_args_get_logical_steps_t;

/* M4 */
typedef struct H5VL_stream_args_wait_step_ready_t {
    uint64_t  timeout_ms;
    uint64_t *physical_step; /* OUT */
    uint64_t *wall_time_ns;  /* OUT; NULL if not wanted */
} H5VL_stream_args_wait_step_ready_t;

/* M7: a subscriber reporting progress explicitly. */
typedef struct H5VL_stream_args_ack_step_t {
    uint64_t physical_step;
} H5VL_stream_args_ack_step_t;

/* M7 */
typedef struct H5VL_stream_args_set_queue_policy_t {
    H5VL_stream_queue_policy_t policy;
    uint64_t                    reserve_slots;
} H5VL_stream_args_set_queue_policy_t;

/* Datatype narrowing: reader-side, amends an existing subscription. */
typedef struct H5VL_stream_args_subscribe_type_t {
    const char *path;
    hid_t       type_id; /* H5I_INVALID_HID clears the narrowing */
} H5VL_stream_args_subscribe_type_t;

/* Rendezvous barrier: writer-side wait for N distinct subscribers. */
typedef struct H5VL_stream_args_wait_subscribers_t {
    uint64_t n_expected;
    uint64_t timeout_ms;
} H5VL_stream_args_wait_subscribers_t;

typedef struct H5VL_stream_args_get_bytes_pushed_t {
    uint64_t *bytes_pushed; /* out */
} H5VL_stream_args_get_bytes_pushed_t;

/* Step retention: writer-side bound on retained committed steps. */
typedef struct H5VL_stream_args_set_retention_t {
    size_t   max_steps;
    uint64_t max_bytes;
} H5VL_stream_args_set_retention_t;

/* M8/M8.5 */
typedef struct H5VL_stream_args_get_subscribed_data_t {
    uint64_t  timeout_ms;
    uint64_t *physical_step; /* OUT */
    char    **path;          /* OUT, newly malloc'd */
    void    **buf;           /* OUT, newly malloc'd */
    size_t   *size;          /* OUT */
    uint64_t *elem_start;    /* OUT */
    uint64_t *elem_count;    /* OUT */
    uint32_t *delivery;      /* OUT, H5VL_STREAM_DELIVERY_* -- may be NULL */
} H5VL_stream_args_get_subscribed_data_t;

/* M10 */
typedef struct H5VL_stream_args_get_stream_schema_t {
    uint64_t           timeout_ms;
    uint64_t          *physical_step; /* OUT; NULL if not wanted */
    size_t            *n_vars;        /* OUT */
    H5F_stream_var_t **vars;          /* OUT, newly allocated */
} H5VL_stream_args_get_stream_schema_t;

/*-------------------------------------------------------------------------
 * Default connector info.
 *
 * The pass-through template treats a FAPL with no connector info as an error.
 * That makes the two most natural ways to use a connector fail:
 *
 *   H5Pset_vol(fapl, vol_id, NULL);          -- no info supplied
 *   HDF5_VOL_CONNECTOR=vol-stream            -- no info string
 *
 * The latter is how the M0 exit gate drives HDF5's test/API suite, so
 * defaulting the under-VOL to native is required, not just friendlier.
 *
 * Heap-allocated with a reference taken on the native connector, so the
 * existing H5VL_stream_info_free() call sites need no special case.
 *-------------------------------------------------------------------------
 */
static H5VL_stream_info_t *
H5VL__stream_default_info(void)
{
    H5VL_stream_info_t *info;

    if (NULL == (info = (H5VL_stream_info_t *)calloc(1, sizeof(H5VL_stream_info_t))))
        return NULL;

    info->under_vol_id   = H5VL_NATIVE;
    info->under_vol_info = NULL;

    /* info_free() decrements this */
    if (H5Iinc_ref(info->under_vol_id) < 0) {
        free(info);
        return NULL;
    }

    return info;
} /* end H5VL__stream_default_info() */

/* vol-stream connector class struct */
const H5VL_class_t H5VL_stream_g = {
    H5VL_VERSION,                            /* VOL class struct version */
    (H5VL_class_value_t)H5VL_STREAM_VALUE, /* value        */
    H5VL_STREAM_NAME,                      /* name         */
    H5VL_STREAM_VERSION,                   /* connector version */
    0,                                       /* capability flags */
    H5VL_stream_init,                  /* initialize   */
    H5VL_stream_term,                  /* terminate    */
    {
        /* info_cls */
        sizeof(H5VL_stream_info_t), /* size    */
        H5VL_stream_info_copy,      /* copy    */
        H5VL_stream_info_cmp,       /* compare */
        H5VL_stream_info_free,      /* free    */
        H5VL_stream_info_to_str,    /* to_str  */
        H5VL_stream_str_to_info     /* from_str */
    },
    {
        /* wrap_cls */
        H5VL_stream_get_object,    /* get_object   */
        H5VL_stream_get_wrap_ctx,  /* get_wrap_ctx */
        H5VL_stream_wrap_object,   /* wrap_object  */
        H5VL_stream_unwrap_object, /* unwrap_object */
        H5VL_stream_free_wrap_ctx  /* free_wrap_ctx */
    },
    {
        /* attribute_cls */
        H5VL_stream_attr_create,   /* create */
        H5VL_stream_attr_open,     /* open */
        H5VL_stream_attr_read,     /* read */
        H5VL_stream_attr_write,    /* write */
        H5VL_stream_attr_get,      /* get */
        H5VL_stream_attr_specific, /* specific */
        H5VL_stream_attr_optional, /* optional */
        H5VL_stream_attr_close     /* close */
    },
    {
        /* dataset_cls */
        H5VL_stream_dataset_create,   /* create */
        H5VL_stream_dataset_open,     /* open */
        H5VL_stream_dataset_read,     /* read */
        H5VL_stream_dataset_write,    /* write */
        H5VL_stream_dataset_get,      /* get */
        H5VL_stream_dataset_specific, /* specific */
        H5VL_stream_dataset_optional, /* optional */
        H5VL_stream_dataset_close     /* close */
    },
    {
        /* datatype_cls */
        H5VL_stream_datatype_commit,   /* commit */
        H5VL_stream_datatype_open,     /* open */
        H5VL_stream_datatype_get,      /* get_size */
        H5VL_stream_datatype_specific, /* specific */
        H5VL_stream_datatype_optional, /* optional */
        H5VL_stream_datatype_close     /* close */
    },
    {
        /* file_cls */
        H5VL_stream_file_create,   /* create */
        H5VL_stream_file_open,     /* open */
        H5VL_stream_file_get,      /* get */
        H5VL_stream_file_specific, /* specific */
        H5VL_stream_file_optional, /* optional */
        H5VL_stream_file_close     /* close */
    },
    {
        /* group_cls */
        H5VL_stream_group_create,   /* create */
        H5VL_stream_group_open,     /* open */
        H5VL_stream_group_get,      /* get */
        H5VL_stream_group_specific, /* specific */
        H5VL_stream_group_optional, /* optional */
        H5VL_stream_group_close     /* close */
    },
    {
        /* link_cls */
        H5VL_stream_link_create,   /* create */
        H5VL_stream_link_copy,     /* copy */
        H5VL_stream_link_move,     /* move */
        H5VL_stream_link_get,      /* get */
        H5VL_stream_link_specific, /* specific */
        H5VL_stream_link_optional  /* optional */
    },
    {
        /* object_cls */
        H5VL_stream_object_open,     /* open */
        H5VL_stream_object_copy,     /* copy */
        H5VL_stream_object_get,      /* get */
        H5VL_stream_object_specific, /* specific */
        H5VL_stream_object_optional  /* optional */
    },
    {
        /* introspect_cls */
        H5VL_stream_introspect_get_conn_cls,  /* get_conn_cls */
        H5VL_stream_introspect_get_cap_flags, /* get_cap_flags */
        H5VL_stream_introspect_opt_query,     /* opt_query */
    },
    {
        /* request_cls */
        H5VL_stream_request_wait,     /* wait */
        H5VL_stream_request_notify,   /* notify */
        H5VL_stream_request_cancel,   /* cancel */
        H5VL_stream_request_specific, /* specific */
        H5VL_stream_request_optional, /* optional */
        H5VL_stream_request_free      /* free */
    },
    {
        /* blob_cls */
        H5VL_stream_blob_put,      /* put */
        H5VL_stream_blob_get,      /* get */
        H5VL_stream_blob_specific, /* specific */
        H5VL_stream_blob_optional  /* optional */
    },
    {
        /* token_cls */
        H5VL_stream_token_cmp,     /* cmp */
        H5VL_stream_token_to_str,  /* to_str */
        H5VL_stream_token_from_str /* from_str */
    },
    H5VL_stream_optional /* optional */
};

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_new_obj
 *
 * Purpose:     Create a new pass through object for an underlying object
 *
 * Return:      Success:    Pointer to the new pass through object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static H5VL_stream_t *
H5VL_stream_new_obj(void *under_obj, hid_t under_vol_id)
{
    H5VL_stream_t *new_obj;

    /* The template this is derived from dereferenced calloc()'s result
     * unchecked. Roughly thirty call sites here already test the return for
     * NULL and several have real cleanup paths that depend on it, so the one
     * place that decides whether NULL is possible has to be the one place
     * that checks. */
    if (NULL == (new_obj = (H5VL_stream_t *)calloc(1, sizeof(H5VL_stream_t))))
        return NULL;

    new_obj->under_object = under_obj;
    new_obj->under_vol_id = under_vol_id;
    /* calloc() zeroes this to 0, a live hid_t value, not "unset". */
    new_obj->pending_resize_space = H5I_INVALID_HID;

    H5Iinc_ref(new_obj->under_vol_id);

    return new_obj;
} /* end H5VL__stream_new_obj() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_free_obj
 *
 * Purpose:     Release a pass through object
 *
 * Note:	Take care to preserve the current HDF5 error stack
 *		when calling HDF5 API calls.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_free_obj(H5VL_stream_t *obj)
{
    hid_t err_id;

    err_id = H5Eget_current_stack();

    H5Idec_ref(obj->under_vol_id);

    H5Eset_current_stack(err_id);

    free(obj->path);
    if (obj->pending_resize_space > 0)
        H5Sclose(obj->pending_resize_space);
    if (obj->file_state)
        H5VL__stream_file_state_decref(obj->file_state);
    free(obj);

    return 0;
} /* end H5VL__stream_free_obj() */

/*-------------------------------------------------------------------------
 * M2 step-capture helpers
 *
 * Together these give every wrapped object a borrowed, refcounted pointer to
 * its file's step state (H5VL_stream_file_state_t) and its own absolute path
 * from the file root, without changing H5VL_stream_new_obj()'s signature at
 * its ~30 existing call sites -- H5VL__stream_new_child_obj() wraps it.
 *-------------------------------------------------------------------------
 */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_file_state_new
 *
 * Purpose:     Allocate step state for a newly created/opened file. Returned
 *              with refcount 1, representing the file wrapper's own
 *              reference; H5VL__stream_new_child_obj() adds one more per
 *              child object opened under the file.
 *
 * Return:      Success:    New, zeroed file state (step_state == 0 ==
 *                           H5F_STEP_NOT_IN_STEP)
 *              Failure:    NULL
 *-------------------------------------------------------------------------
 */
static H5VL_stream_file_state_t *
H5VL__stream_file_state_new(void)
{
    H5VL_stream_file_state_t *fs;

    if (NULL == (fs = (H5VL_stream_file_state_t *)calloc(1, sizeof(H5VL_stream_file_state_t))))
        return NULL;

    fs->refcount           = 1;
    fs->cfg_stage_payload  = -1;
    fs->cfg_bulk_threshold = -1;

    return fs;
} /* end H5VL__stream_file_state_new() */

/*-------------------------------------------------------------------------
 * Per-file configuration (H5Pset_fapl_stream()). The config travels in the
 * connector info, so these helpers give it value semantics: its two strings
 * are owned copies wherever a config is stored.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_config_copy(H5VL_stream_config_t *dst, const H5VL_stream_config_t *src)
{
    *dst           = *src;
    dst->na        = src->na ? strdup(src->na) : NULL;
    dst->spill_dir = src->spill_dir ? strdup(src->spill_dir) : NULL;
} /* end H5VL__stream_config_copy() */

static void
H5VL__stream_config_free(H5VL_stream_config_t *c)
{
    free((char *)(uintptr_t)c->na);
    free((char *)(uintptr_t)c->spill_dir);
    c->na = c->spill_dir = NULL;
} /* end H5VL__stream_config_free() */

static int
H5VL__stream_strcmp_null(const char *a, const char *b)
{
    if (!a || !b)
        return (a != NULL) - (b != NULL);
    return strcmp(a, b);
} /* end H5VL__stream_strcmp_null() */

/* The file's settings, from its FAPL's connector info. A config of version 0
 * (none given) leaves every setting at its default. */
static void
H5VL__stream_apply_config(H5VL_stream_file_state_t *fs, const H5VL_stream_config_t *c)
{
    if (!fs || !c || c->version == 0)
        return;
    fs->cfg_na             = c->na ? strdup(c->na) : NULL;
    fs->cfg_spill_dir      = c->spill_dir ? strdup(c->spill_dir) : NULL;
    fs->cfg_stage_payload  = c->stage_payload < 0 ? -1 : (c->stage_payload ? 1 : 0);
    fs->cfg_max_pending    = c->max_pending_bytes;
    fs->cfg_concentration  = c->concentration;
    fs->cfg_bulk_threshold = c->bulk_threshold < 0 ? -1 : c->bulk_threshold;
    fs->cfg_overlay        = c->overlay == 1;
    fs->cfg_step_boundary  = (c->step_boundary == H5VL_STREAM_STEP_BOUNDARY_CLOSE ||
                             c->step_boundary == H5VL_STREAM_STEP_BOUNDARY_FLUSH)
                                 ? c->step_boundary
                                 : H5VL_STREAM_STEP_BOUNDARY_EXPLICIT;
} /* end H5VL__stream_apply_config() */

static void
H5VL__stream_file_state_incref(H5VL_stream_file_state_t *fs)
{
    fs->refcount++;
} /* end H5VL__stream_file_state_incref() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_file_under
 *
 * Purpose:     The file's underlying object, or NULL once it has been closed.
 *
 *              file_under_object is the FILE wrapper's own under_object,
 *              borrowed by file_state so a wrapper several levels deep can
 *              route an absolute "/step/<k>/<path>" open through the file
 *              root (the M3 plan's "Critical finding #1"). The borrow has a
 *              lifetime the code did not previously respect:
 *              H5VL_stream_file_close() calls H5VLfile_close() on that object
 *              and then drops file_state's reference, but if any child
 *              wrapper is still open the refcount stays positive and
 *              file_state outlives the object it points at. Every reader
 *              resolution path then routed through freed memory.
 *
 *              It has not bitten in practice because the native connector's
 *              default weak close degree keeps the H5F_t alive until the last
 *              object closes -- but that is the *under* connector's policy,
 *              not a promise this connector is entitled to rely on, and a
 *              connector that frees eagerly would turn every one of those
 *              paths into a use-after-free.
 *
 *              Returning NULL rather than a dangling pointer converts that
 *              into a clean, reportable failure at the one place the borrow
 *              is consumed.
 *
 * Return:      The underlying file object, or NULL if it is gone.
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_file_under(H5VL_stream_file_state_t *fs)
{
    if (!fs || fs->file_under_closed)
        return NULL;

    return fs->file_under_object;
} /* end H5VL__stream_file_under() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_pending_entry_clear
 *
 * Purpose:     Release everything a pending entry owns: its live hid_t
 *              copies (captured but never yet encoded), path, and payload.
 *              Safe to call on an entry whose fields are still zeroed.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_pending_entry_clear(H5VL_stream_pending_entry_t *e)
{
    /* H5Iis_valid(): a step left open when HDF5 shuts down is discarded by
     * the file close, which runs after the library has already closed every
     * datatype, dataspace and property list ID (t_exit_midstep). */
    if (e->type_id > 0 && H5Iis_valid(e->type_id) > 0)
        H5Tclose(e->type_id);
    if (e->space_id > 0 && H5Iis_valid(e->space_id) > 0)
        H5Sclose(e->space_id);
    if (e->dcpl_id > 0 && H5Iis_valid(e->dcpl_id) > 0)
        H5Pclose(e->dcpl_id);
    if (e->dapl_id > 0 && H5Iis_valid(e->dapl_id) > 0)
        H5Pclose(e->dapl_id);
    free(e->path);
    free(e->payload);
    memset(e, 0, sizeof(*e));
} /* end H5VL__stream_pending_entry_clear() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_pending_discard_all
 *
 * Purpose:     Drop every pending entry without replaying it -- used at
 *              end_step after a successful replay, and at file_close if a
 *              step was left open (an unclosed step was never durably
 *              committed, consistent with the M1 stance that an unclosed
 *              step is a bug in the caller rather than something to rescue).
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_pending_discard_all(H5VL_stream_file_state_t *fs)
{
    size_t i;

    for (i = 0; i < fs->n_pending; i++)
        H5VL__stream_pending_entry_clear(&fs->pending[i]);

    free(fs->pending);
    fs->pending       = NULL;
    fs->n_pending     = 0;
    fs->cap_pending   = 0;
    fs->pending_bytes = 0;
} /* end H5VL__stream_pending_discard_all() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_file_state_decref
 *
 * Purpose:     Drop a reference; frees the pending-entry buffer, the M3
 *              reader indexes, and the struct itself once the last wrapper
 *              (file or child) referring to it closes.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_file_state_decref(H5VL_stream_file_state_t *fs)
{
    size_t i;

    if (--fs->refcount > 0)
        return;

    H5VL__stream_pending_discard_all(fs);
    free(fs->retain_bytes);
    free(fs->logical_ids);

    for (i = 0; i < fs->n_steps_total; i++)
        free(fs->step_logical_ids[i]);
    free(fs->step_logical_ids);
    free(fs->n_logical_per_step);
    free(fs->logical_map);

    for (i = 0; i < fs->n_path_index; i++) {
        free(fs->path_index[i].path);
        free(fs->path_index[i].steps);
    }
    free(fs->path_index);
    H5VL__stream_pathmap_clear(&fs->path_index_map);

    H5VL__stream_type_cache_clear(fs->write_type_cache, fs->n_write_type_cache);
    H5VL__stream_type_cache_clear(fs->replay_type_cache, fs->n_replay_type_cache);
    H5VL__stream_pathmap_clear(&fs->write_type_map);
    H5VL__stream_pathmap_clear(&fs->replay_type_map);

    /* M4: an unclosed step at file_close() leaves current_completion set --
     * same "no partial-step state worth preserving" reasoning as an unclosed
     * step's pending buffer above. Any request object still holding a
     * reference keeps the cell alive (it stays pending forever, which is
     * correct: the step it belonged to was never committed) until that
     * request is freed too. */
    if (fs->current_completion)
        H5VL__stream_step_completion_decref(fs->current_completion);

#ifdef VOL_STREAM_HAVE_BAKE
    /* M7: any step still sitting in BAKE at file_close() is simply
     * abandoned, same "no partial-step state worth preserving" reasoning as
     * an unclosed step's pending buffer above -- vs_bake_stop() releases the
     * target itself without needing each region drained first.
     *
     * Must run BEFORE vs_tr_stop() below: the BAKE provider and its abt-io
     * instance are registered on fs->transport's own margo instance, so
     * tearing that instance down (vs_tr_stop() -> margo_finalize()) first
     * destroys the Argobots execution streams BAKE/abt-io still have
     * resources on -- observed directly as an ABT_finalize() assertion
     * failure ("p_xstream_head == NULL") when this was ordered the other
     * way around. */
    for (i = 0; i < fs->n_pending_spill; i++)
        free(fs->pending_spill[i].desc);
    free(fs->pending_spill);
    if (fs->spill_bake)
        vs_bake_stop(fs->spill_bake);
    free(fs->spill_dir);
#endif
    free(fs->cfg_na);
    free(fs->cfg_spill_dir);
    {
        size_t k;

        for (k = 0; k < fs->n_overlay; k++)
            free(fs->overlay[k].path);
        free(fs->overlay);
        for (k = 0; k < fs->n_group_attrs; k++)
            free(fs->group_attrs[k]);
        free(fs->group_attrs);
        for (k = 0; k < fs->n_links; k++) {
            free(fs->links[k].path);
            free(fs->links[k].target);
        }
        free(fs->links);
    }

#ifdef VOL_STREAM_HAVE_MERCURY
    H5VL__stream_schema_clear(fs);

    /* The writer is leaving: say so durably, for a reader that never learned
     * which member it was -- see H5VL__stream_done_marker_path(). */
    if (fs->transport && !fs->is_reader)
        H5VL__stream_done_marker_write(fs);
    if (fs->transport)
        vs_tr_stop(fs->transport);
#endif
    free(fs->done_marker);

#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm)
        MPI_Comm_free(&fs->comm);
#endif

    free(fs);
} /* end H5VL__stream_file_state_decref() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_step_completion_new/incref/decref
 *
 * Purpose:     The M4 deferred-request completion cell -- see its typedef's
 *              comment. _new() starts refcount at 1 (the caller's own
 *              reference, typically file_state->current_completion);
 *              request_wait/notify/cancel/free on a request created by
 *              H5VL__stream_make_deferred_request() drop the reference they
 *              took when the request was made available to the application.
 *-------------------------------------------------------------------------
 */
static H5VL_stream_step_completion_t *
H5VL__stream_step_completion_new(void)
{
    H5VL_stream_step_completion_t *c;

    if (NULL == (c = (H5VL_stream_step_completion_t *)malloc(sizeof(*c))))
        return NULL;
    c->refcount    = 1;
    c->status      = 0;
    c->notify_list = NULL;
    return c;
} /* end H5VL__stream_step_completion_new() */

static void
H5VL__stream_step_completion_incref(H5VL_stream_step_completion_t *c)
{
    c->refcount++;
} /* end H5VL__stream_step_completion_incref() */

static void
H5VL__stream_step_completion_decref(H5VL_stream_step_completion_t *c)
{
    if (--c->refcount == 0) {
        H5VL_stream_step_notify_t *n = c->notify_list;

        while (n) {
            H5VL_stream_step_notify_t *next = n->next;

            free(n);
            n = next;
        }
        free(c);
    }
} /* end H5VL__stream_step_completion_decref() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_make_deferred_request
 *
 * Purpose:     Populate *req with a request object for a dataset/attribute
 *              write just captured into fs's pending buffer. Lazily creates
 *              fs->current_completion if this is the first deferred request
 *              of the open step (begin_step() does not allocate one
 *              up front, since most steps never have req != NULL -- ordinary
 *              H5Dwrite()/H5Awrite() pass req == NULL).
 *
 *              Does nothing when req is NULL, which is the common case and
 *              not an error: a connector may always complete an operation
 *              synchronously and report no request, and the payload is
 *              already safely copied into the pending entry by the time this
 *              is called either way. What the returned request tracks is
 *              durability -- whether end_step()'s replay has landed this
 *              entry in the underlying file -- not buffer safety.
 *
 * Return:      Success:    0 (including the req == NULL no-op case)
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_make_deferred_request(H5VL_stream_file_state_t *fs, void **req)
{
    H5VL_stream_t *r;

    if (!req)
        return 0;

    if (!fs->current_completion && NULL == (fs->current_completion = H5VL__stream_step_completion_new()))
        return -1;

    if (NULL == (r = (H5VL_stream_t *)calloc(1, sizeof(*r))))
        return -1;

    H5VL__stream_step_completion_incref(fs->current_completion);
    r->obj_state           = H5VL_STREAM_OBJ_DEFERRED_REQUEST;
    r->deferred_completion = fs->current_completion;
    /* under_vol_id/under_object are deliberately left at their calloc()
     * default (0/NULL): this object is never passed to H5VLrequest_*() on
     * an underlying connector, only handled directly by obj_state ==
     * H5VL_STREAM_OBJ_DEFERRED_REQUEST branches below, and it must NOT be
     * freed via H5VL_stream_free_obj() -- that calls H5Idec_ref() on
     * under_vol_id, which we never incremented. See
     * H5VL__stream_deferred_request_free(). */

    *req = r;
    return 0;
} /* end H5VL__stream_make_deferred_request() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_deferred_request_free
 *
 * Purpose:     Release a request object made by
 *              H5VL__stream_make_deferred_request() -- drops its reference
 *              on the shared completion cell, freeing it if this was the
 *              last one. Deliberately not H5VL_stream_free_obj(): that
 *              function calls H5Idec_ref() on under_vol_id, a reference this
 *              request object never took.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_deferred_request_free(H5VL_stream_t *r)
{
    H5VL__stream_step_completion_decref(r->deferred_completion);
    free(r);
} /* end H5VL__stream_deferred_request_free() */

#ifdef VOL_STREAM_HAVE_MERCURY
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_transport_na
 *
 * Purpose:     The Mercury NA plugin string to start the transport with, or
 *              NULL if the transport is not requested for this process.
 *              VOL_STREAM_NA opts in explicitly (default: unset, transport
 *              off) rather than a connector-info flag, so M0-M3's info
 *              struct (and its info_to_str/str_to_info/info_copy/info_cmp
 *              callbacks) need no change -- see docs/dev-plan.md's M4
 *              section on this choice.
 *-------------------------------------------------------------------------
 */
static const char *
H5VL__stream_transport_na(const H5VL_stream_file_state_t *fs)
{
    const char *env = getenv("VOL_STREAM_NA");

    return env ? env : fs->cfg_na;
} /* end H5VL__stream_transport_na() */

#ifdef VOL_STREAM_HAVE_BAKE
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_spill_dir
 *
 * Purpose:     M7: where a writer's BAKE-backed Spill target file lives.
 *              VOL_STREAM_SPILL_DIR opts in explicitly, same convention as
 *              VOL_STREAM_NA above; falls back to /tmp (node-local on any
 *              normal HPC node, the whole point of Spill) rather than
 *              failing, since the connector cannot know a better default
 *              and the fallback still satisfies "node-local".
 *-------------------------------------------------------------------------
 */
static const char *
H5VL__stream_spill_dir(const H5VL_stream_file_state_t *fs)
{
    const char *dir = getenv("VOL_STREAM_SPILL_DIR");

    if (!dir)
        dir = fs->cfg_spill_dir;
    return dir ? dir : "/tmp";
} /* end H5VL__stream_spill_dir() */
#endif

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_ssg_group_path
 *
 * Purpose:     Path of the sidecar file a writer stores its SSG group id
 *              to (via vs_tr_writer_start_group()), and a reader loads it
 *              from (via vs_tr_reader_join_group()): "<filename>.vsgroup".
 *              Caller frees the returned string.
 *-------------------------------------------------------------------------
 */
static char *
H5VL__stream_ssg_group_path(const char *filename)
{
    char  *path;
    size_t len = strlen(filename) + strlen(".vsgroup") + 1;

    if (NULL == (path = (char *)malloc(len)))
        return NULL;
    snprintf(path, len, "%s.vsgroup", filename);
    return path;
} /* end H5VL__stream_ssg_group_path() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_done_marker_path
 *
 * Purpose:     "<filename>.vsdone", the writer's "closed" marker. The writer
 *              removes a stale one when it starts the stream and creates it,
 *              atomically, when the file state is torn down -- after its
 *              last step was announced and before it leaves the group. So a
 *              reader can tell a stream that has not started (no .vsgroup)
 *              from one that is running (.vsgroup, no .vsdone) from one
 *              that finished (.vsdone), which the membership updates alone
 *              could not when the reader never learned which member was the
 *              writer. A sidecar rather than an attribute in the file: a
 *              reader that opened the file while the writer ran cannot see
 *              metadata the writer adds later, and Flock owns and rewrites
 *              the .vsgroup file. A writer that is killed leaves none; SWIM
 *              covers it once the reader knows the writer.
 *-------------------------------------------------------------------------
 */
static char *
H5VL__stream_done_marker_path(const char *filename)
{
    size_t len  = strlen(filename) + strlen(".vsdone") + 1;
    char  *path = (char *)malloc(len);

    if (path)
        snprintf(path, len, "%s.vsdone", filename);
    return path;
} /* end H5VL__stream_done_marker_path() */

/* The writer's side of the marker: written to "<marker>.tmp" and renamed,
 * so a reader never sees a partial one. */
static void
H5VL__stream_done_marker_write(const H5VL_stream_file_state_t *fs)
{
    char  tmp[4096];
    FILE *f;

    if (!fs->done_marker || snprintf(tmp, sizeof(tmp), "%s.tmp", fs->done_marker) >= (int)sizeof(tmp))
        return;
    if (NULL == (f = fopen(tmp, "w")))
        return;
    fprintf(f, "vol-stream: the writer closed this stream after %llu committed step(s)\n",
            (unsigned long long)fs->physical_step);
    if (fclose(f) != 0 || rename(tmp, fs->done_marker) != 0)
        unlink(tmp);
} /* end H5VL__stream_done_marker_write() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_transport_start_writer
 *
 * Purpose:     If VOL_STREAM_NA is set, start the transport for a writer:
 *              start Margo, create this process's single-member SSG group,
 *              and store its id to name's sidecar file so a reader can join
 *              it. Not an error for VOL_STREAM_NA to be unset (fs->transport
 *              stays NULL, matching M0-M3 exactly) or for Margo/SSG/the
 *              sidecar write to fail -- a writer proceeding with no readers
 *              listening is exactly the M5 exit gate this is building
 *              toward, so a transport that never comes up must not fail
 *              file_create()/file_open().
 *
 *              Flushes the underlying file before publishing the sidecar:
 *              a reader that opens the moment the sidecar appears must see
 *              a durable superblock, not race H5Fcreate()'s own buffered
 *              writes -- "file signature not found" otherwise.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_transport_start_writer(H5VL_stream_file_state_t *fs, const char *name)
{
    const char *na_str = H5VL__stream_transport_na(fs);
    char       *group_file;

    if (!na_str)
        return;
    if (NULL == (fs->transport = vs_tr_start(na_str)))
        return;
    vs_tr_set_bulk_threshold(fs->transport, fs->cfg_bulk_threshold);

    /* M8.5 precision, and M9 predicate pushdown: register once, right after
     * start -- see vs_tr_set_refilter_cb()'s comment. All writer-side
     * callbacks, so this is the only place any of them needs to be set. */
    vs_tr_set_refilter_cb(fs->transport, H5VL__stream_refilter_for_subscriber);
    vs_tr_set_refilter_shape_cb(fs->transport, H5VL__stream_refilter_shape_for_subscriber);
    vs_tr_set_convert_cb(fs->transport, H5VL__stream_convert_for_subscriber);
    vs_tr_set_predicate_cb(fs->transport, H5VL__stream_eval_predicate);
    vs_tr_set_selection_cb(fs->transport, H5VL__stream_selection_runs);

    {
        H5VL_file_specific_args_t flush_args;

        flush_args.op_type            = H5VL_FILE_FLUSH;
        flush_args.args.flush.obj_type = H5I_FILE;
        flush_args.args.flush.scope    = H5F_SCOPE_GLOBAL;
        H5VLfile_specific(H5VL__stream_file_under(fs), fs->file_under_vol_id, &flush_args,
                           H5P_DATASET_XFER_DEFAULT, NULL);
    }

    /* A marker from an earlier run of this file would say the stream about
     * to start has already finished: remove it before a reader can find the
     * new group file. */
    if (NULL != (fs->done_marker = H5VL__stream_done_marker_path(name)))
        unlink(fs->done_marker);

    if (NULL != (group_file = H5VL__stream_ssg_group_path(name))) {
        vs_tr_writer_start_group(fs->transport, group_file);
        free(group_file);
    }
} /* end H5VL__stream_transport_start_writer() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_transport_start_reader
 *
 * Purpose:     If VOL_STREAM_NA is set, start the transport for a reader:
 *              start Margo, then look for name's SSG group-id sidecar file
 *              and join the group there. The writer may not have created it
 *              yet (file_open() racing file_create() across two processes
 *              is the whole point of M4's exit gate), so this retries for
 *              up to 5 seconds rather than failing on the first miss --
 *              still bounded, so a writer that never shows up does not hang
 *              file_open() forever. Joining the group is what gives this
 *              reader a "coherent view" as of whatever step the writer has
 *              already committed -- see vs_tr_reader_join_group()'s comment.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_transport_start_reader(H5VL_stream_file_state_t *fs, const char *name)
{
    const char *na_str = H5VL__stream_transport_na(fs);
    char       *group_file;
    int         attempt;

    if (!na_str)
        return;
    if (NULL == (fs->transport = vs_tr_start(na_str)))
        return;

    /* Also registered on the reader, not just the writer. The selection
     * callback is a pure decode -- given a subscriber's encoded space, the
     * write's encoded space and a range, it returns the runs where they
     * intersect -- so it is equally usable from whichever side happens to be
     * doing the narrowing. tr_mercury.c narrows in the writer and never calls
     * it here; a transport whose narrowing can only happen at the consumer
     * (a broker-backed one, where the producer cannot know what any consumer
     * wants) needs it on this side or it is stuck routing bounding boxes. */
    vs_tr_set_selection_cb(fs->transport, H5VL__stream_selection_runs);

    if (NULL == (group_file = H5VL__stream_ssg_group_path(name)))
        return;
    fs->done_marker = H5VL__stream_done_marker_path(name);

    for (attempt = 0; attempt < 50; attempt++) {
        FILE *f;

        /* The writer already closed the stream: there is no one to join (its
         * group file may still name it), and the stream is at its end. */
        if (fs->done_marker && access(fs->done_marker, F_OK) == 0) {
            vs_tr_reader_set_done_marker(fs->transport, fs->done_marker, 1);
            break;
        }
        if ((f = fopen(group_file, "r"))) {
            fclose(f);
            vs_tr_reader_set_done_marker(fs->transport, fs->done_marker, 0);
            vs_tr_reader_join_group(fs->transport, group_file);
            break;
        }
        usleep(100000); /* 100ms */
    }
    free(group_file);
} /* end H5VL__stream_transport_start_reader() */
#endif /* VOL_STREAM_HAVE_MERCURY */

#ifdef H5_HAVE_PARALLEL
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_detect_mpi_comm
 *
 * Purpose:     If fapl_id carries the MPI-IO VFD (H5Pset_fapl_mpio() was
 *              called on it, or an ancestor FAPL it was copied from), pull
 *              out the communicator and record it on fs, making this file's
 *              step boundaries collective -- see H5VL_stream_file_optional()'s
 *              begin_step/end_step handling. Not an error for the fapl to
 *              carry no MPI-IO VFD at all: that is the ordinary serial case,
 *              and fs->has_comm simply stays 0 (its calloc() default),
 *              matching M0-M5 behavior exactly.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_detect_mpi_comm(H5VL_stream_file_state_t *fs, hid_t fapl_id)
{
    MPI_Comm    comm;
    MPI_Info    info;
    H5E_auto2_t old_func;
    void       *old_data;
    hid_t       err_id;
    herr_t      r;

    /* H5Pget_fapl_mpio() errors on a fapl that does not use the MPI-IO
     * VFD -- the ordinary case -- so probe quietly rather than assume,
     * same idiom as H5VL__stream_reader_build_index()'s missing-/step
     * probe. */
    H5Eget_auto2(H5E_DEFAULT, &old_func, &old_data);
    H5Eset_auto2(H5E_DEFAULT, NULL, NULL);
    err_id = H5Eget_current_stack();
    r = H5Pget_fapl_mpio(fapl_id, &comm, &info);
    H5Eset_current_stack(err_id);
    H5Eset_auto2(H5E_DEFAULT, old_func, old_data);

    if (r < 0)
        return;

    /* H5Pget_fapl_mpio() already hands back a fresh duplicate of the
     * stored communicator (its own doc comment says so) -- ours to keep
     * and free in H5VL__stream_file_state_decref(), no extra
     * MPI_Comm_dup() needed. */
    if (info != MPI_INFO_NULL)
        MPI_Info_free(&info);

    fs->comm     = comm;
    fs->has_comm = 1;
    MPI_Comm_rank(fs->comm, &fs->mpi_rank);
    MPI_Comm_size(fs->comm, &fs->mpi_size);
} /* end H5VL__stream_detect_mpi_comm() */
#endif /* H5_HAVE_PARALLEL */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_child_path
 *
 * Purpose:     Build an absolute path for a child of parent_path (the file
 *              root's own path is ""). Returns NULL (propagating
 *              "unresolvable") if parent_path is NULL.
 *
 *              M3: strips any leading '/' from name first. Without this, a
 *              path built incrementally (H5Gcreate2(fid,"grp",...) then
 *              H5Dcreate2(grp,"sub",...), captured as "/grp/sub") and the
 *              same object opened in one shot the way a reader naturally
 *              would (H5Dopen2(fid, "/grp/sub", ...)) produce two different
 *              strings -- child_path("", "/grp/sub") would otherwise yield
 *              "//grp/sub", not matching the index key "/grp/sub" real data
 *              was captured under. Both write-time capture and read-time
 *              lookup go through this one helper, so normalizing here
 *              guarantees they agree by construction.
 *
 * Return:      Success:    malloc'd path the caller owns
 *              Failure:    NULL
 *-------------------------------------------------------------------------
 */
static char *
H5VL__stream_child_path(const char *parent_path, const char *name)
{
    char  *path;
    size_t len;

    if (!parent_path || !name)
        return NULL;

    while (*name == '/')
        name++;

    len  = strlen(parent_path) + 1 /* '/' */ + strlen(name) + 1 /* '\0' */;
    if (NULL == (path = (char *)malloc(len)))
        return NULL;

    snprintf(path, len, "%s/%s", parent_path, name);

    return path;
} /* end H5VL__stream_child_path() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_attr_path
 *
 * Purpose:     Build the manifest path for an attribute: parent_path + '@'
 *              + name (e.g. "/data@units"), separating the attribute
 *              namespace from the object namespace so it can never collide
 *              with a dataset/group path. The one place this convention is
 *              defined; both write-time capture (H5VL_stream_attr_create())
 *              and M3 read-time lookup (H5VL__stream_reader_open_attr())
 *              call this instead of constructing it themselves.
 *
 * Return:      Success:    malloc'd path the caller owns
 *              Failure:    NULL
 *-------------------------------------------------------------------------
 */
static char *
H5VL__stream_attr_path(const char *parent_path, const char *name)
{
    char  *path;
    size_t len;

    if (!parent_path || !name)
        return NULL;

    len = strlen(parent_path) + 1 /* '@' */ + strlen(name) + 1 /* '\0' */;
    if (NULL == (path = (char *)malloc(len)))
        return NULL;

    snprintf(path, len, "%s@%s", parent_path, name);

    return path;
} /* end H5VL__stream_attr_path() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_new_child_obj
 *
 * Purpose:     H5VL_stream_new_obj(), plus the M2 path/file_state bookkeeping
 *              a child object (dataset, attribute, group, datatype) needs.
 *              file_state may be NULL (an untraceable parent, e.g. the result
 *              of wrap_object()); parent_path may be NULL (an unresolvable
 *              creation entry point, e.g. BY_NAME/BY_IDX/BY_TOKEN) -- either
 *              way the child is simply left without that piece of
 *              bookkeeping rather than failing, so a non-BY_SELF create still
 *              passes through correctly, just uncaptured.
 *
 * Return:      Success:    Pointer to the new wrapper
 *              Failure:    NULL
 *-------------------------------------------------------------------------
 */
static H5VL_stream_t *
H5VL__stream_new_child_obj(void *under_obj, hid_t under_vol_id, H5VL_stream_file_state_t *file_state,
                            const char *parent_path, const char *name)
{
    H5VL_stream_t *new_obj;

    if (NULL == (new_obj = H5VL_stream_new_obj(under_obj, under_vol_id)))
        return NULL;

    if (file_state) {
        new_obj->file_state = file_state;
        H5VL__stream_file_state_incref(file_state);
    }
    new_obj->path = H5VL__stream_child_path(parent_path, name);

    return new_obj;
} /* end H5VL__stream_new_child_obj() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_pending_limit
 *
 * Purpose:     How many bytes of captured payload one open step may buffer
 *              before a further capture is refused, or 0 for no limit.
 *
 *              A step buffers every byte it captures until end_step()
 *              replays it, and nothing else bounds that: the array doubles
 *              indefinitely and each entry holds a full private copy. A step
 *              that writes 40 GB buffers 40 GB before the file is touched,
 *              and the process meets the OOM killer rather than an error it
 *              can report.
 *
 *              M7's Spill answers a different question -- it triggers on
 *              reader lag, never on memory pressure, and only at a step
 *              boundary, which is precisely when the buffer is already at
 *              its peak. So it is not the guard this needs.
 *
 *              Opt-in via VOL_STREAM_MAX_PENDING_BYTES, same convention as
 *              VOL_STREAM_NA and VOL_STREAM_SPILL_DIR, and unset by default:
 *              a limit low enough to protect a small node would break a
 *              large one, and the connector cannot know which it is on.
 *              Failing the write loudly is far better than the OOM killer,
 *              and gives an application a signal to size its steps against.
 *
 * Return:      Byte limit, or 0 for unlimited.
 *-------------------------------------------------------------------------
 */
static size_t
H5VL__stream_pending_limit(const H5VL_stream_file_state_t *fs)
{
    static int    resolved = 0, from_env = 0;
    static size_t limit    = 0;

    if (!resolved) {
        const char *s = getenv("VOL_STREAM_MAX_PENDING_BYTES");

        if (s && *s) {
            char             *end;
            unsigned long long v = strtoull(s, &end, 10);

            if (end != s && *end == '\0') {
                limit    = (size_t)v;
                from_env = 1;
            }
        }
        resolved = 1;
    }

    return from_env ? limit : (size_t)fs->cfg_max_pending;
} /* end H5VL__stream_pending_limit() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_pending_append
 *
 * Purpose:     Append a pending entry (by value -- the caller hands off
 *              ownership of entry->path/payload/hid_t copies) to a file's
 *              step buffer, growing it as needed.
 *
 *              Refuses once this step's captured payload would exceed
 *              H5VL__stream_pending_limit(), if one is configured -- see
 *              that function's comment. The caller treats a refusal exactly
 *              like an allocation failure, which is what it is standing in
 *              for.
 *
 * Return:      Success:    Index of the newly appended entry
 *              Failure:    (size_t)-1
 *-------------------------------------------------------------------------
 */
static size_t
H5VL__stream_pending_append(H5VL_stream_file_state_t *fs, const H5VL_stream_pending_entry_t *entry)
{
    size_t limit = H5VL__stream_pending_limit(fs);

    if (limit > 0 && entry->payload_len > 0) {
        /* Both halves matter. The second is the running total; the first
         * catches a single payload already larger than the whole limit, where
         * "limit - payload_len" would wrap and silently admit it. */
        if (entry->payload_len > limit || fs->pending_bytes > limit - entry->payload_len) {
            char msg[224];

            snprintf(msg, sizeof(msg),
                     "this step would buffer %llu bytes, over the %llu-byte pending limit "
                     "(max_pending_bytes, or VOL_STREAM_MAX_PENDING_BYTES) -- refusing the capture. Raise the limit, or "
                     "call H5Fend_step() more often so the step's data reaches the file sooner",
                     (unsigned long long)fs->pending_bytes + (unsigned long long)entry->payload_len,
                     (unsigned long long)limit);
            H5VL_STREAM_ERR(H5VL_stream_err_capture_g, msg);
            return (size_t)-1;
        }
    }

    if (fs->n_pending == fs->cap_pending) {
        size_t                        new_cap = fs->cap_pending ? fs->cap_pending * 2 : 8;
        H5VL_stream_pending_entry_t *grown;

        if (NULL == (grown = (H5VL_stream_pending_entry_t *)realloc(
                         fs->pending, new_cap * sizeof(H5VL_stream_pending_entry_t))))
            return (size_t)-1;

        fs->pending     = grown;
        fs->cap_pending = new_cap;
    }

    fs->pending[fs->n_pending] = *entry;
    fs->pending_bytes += entry->payload_len;

    return fs->n_pending++;
} /* end H5VL__stream_pending_append() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_resolve_space
 *
 * Purpose:     H5S_ALL (0) is a request to use "the obvious dataspace", not a
 *              real dataspace id -- H5Sencode2() on it fails outright. Every
 *              capture path reading a file_space_id/mem_space_id argument
 *              must resolve it through this first.
 *-------------------------------------------------------------------------
 */
static hid_t
H5VL__stream_resolve_space(hid_t space_id, hid_t fallback_space_id)
{
    return (space_id == H5S_ALL) ? fallback_space_id : space_id;
} /* end H5VL__stream_resolve_space() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_type_unsafe_to_capture_1
 *
 * Purpose:     Recursive worker for H5VL__stream_type_unsafe_to_capture().
 *              top_level distinguishes type_id itself from a type_id
 *              reached by recursing into a compound member or array base
 *              type -- see that function's comment for why a top-level
 *              H5T_REFERENCE is exempted here but a nested one is not.
 *
 * Return:      Success:    TRUE/FALSE -- whether type_id (or a member of it,
 *                          for compound/array types) is unsafe to capture
 *              Failure:    -1 (an H5T call itself failed)
 *-------------------------------------------------------------------------
 */
static htri_t
H5VL__stream_type_unsafe_to_capture_1(hid_t type_id, bool top_level)
{
    H5T_class_t cls = H5Tget_class(type_id);

    if (cls == H5T_NO_CLASS)
        return -1;
    if (cls == H5T_VLEN) {
        /* Top-level VL sequences are deep-serialized at capture (see
         * H5VL__stream_vl_serialize()); nested ones, and those over a base
         * type that is itself variable-length, are still rejected. */
        if (top_level && H5VL__stream_type_vl_kind(type_id) != H5VL_STREAM_VL_NONE)
            return 0;
        return 1;
    }
    if (cls == H5T_REFERENCE)
        return top_level ? 0 : 1;
    if (cls == H5T_STRING) {
        htri_t is_vl = H5Tis_variable_str(type_id);

        if (is_vl > 0 && top_level)
            return 0; /* deep-serialized, same as VL sequences above */
        return is_vl;
    }
    if (cls == H5T_COMPOUND) {
        int nmembers = H5Tget_nmembers(type_id);
        int m;

        if (nmembers < 0)
            return -1;
        for (m = 0; m < nmembers; m++) {
            hid_t  member_type = H5Tget_member_type(type_id, m);
            htri_t unsafe;

            if (member_type < 0)
                return -1;
            unsafe = H5VL__stream_type_unsafe_to_capture_1(member_type, false);
            H5Tclose(member_type);
            if (unsafe != 0)
                return unsafe;
        }
        return 0;
    }
    if (cls == H5T_ARRAY) {
        hid_t base_type = H5Tget_super(type_id);
        htri_t unsafe;

        if (base_type < 0)
            return -1;
        unsafe = H5VL__stream_type_unsafe_to_capture_1(base_type, false);
        H5Tclose(base_type);
        return unsafe;
    }
    return 0;
} /* end H5VL__stream_type_unsafe_to_capture_1() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_type_unsafe_to_capture
 *
 * Purpose:     A DsetWrite/Attr capture memcpy()s whatever buffer the
 *              caller handed H5Dwrite()/H5Awrite() straight into the
 *              pending entry's payload, replayed later via a *different*
 *              H5VLdataset_write()/H5VLattr_write() call once end_step()
 *              runs. That is only correct for buffers whose bytes are
 *              self-contained. Variable-length types (H5T_VLEN, and
 *              variable-length strings, H5Tis_variable_str()) violate that:
 *              the buffer is an array of {len, pointer} structs whose
 *              pointers are only valid in the caller's own process memory,
 *              not portable bytes -- capturing them verbatim and replaying
 *              later reads through a pointer that may already be stale (the
 *              caller is free to reclaim it, H5Treclaim(), the moment
 *              H5Dwrite() returns).
 *
 *              H5T_REFERENCE at the TOP level (a plain reference or array of
 *              references, not one buried inside a compound) is NOT rejected
 *              here, unlike earlier in this project's history. Measured
 *              directly (three probe programs, not inferred): a new-style
 *              H5R_ref_t created against an object in *this same file*
 *              (H5R_OBJECT2/H5R_DATASET_REGION2/H5R_ATTR -- the only kind
 *              reachable through this connector's own API, since
 *              H5Rcreate_object() takes a loc_id and constructs a reference
 *              relative to loc_id's own file; there is no way to name a
 *              genuinely foreign file without a loc_id in THAT file, which
 *              would not route through this connector's object_specific()
 *              at all) carries a NULL cached filename pointer -- inspected
 *              directly at the byte level against H5Rpkg.h's private
 *              H5R_ref_priv_obj_t layout. There is no heap pointer to
 *              dangle, so an ordinary memcpy is exactly as safe as for any
 *              other fixed-size scalar type, and end-to-end replay of a
 *              raw-captured reference dataset was verified to resolve to
 *              the correct target. A prior attempt at a separate
 *              name-translation capture path (call H5Rget_obj_name() from
 *              inside dataset_write, or cache token -> logical path at
 *              H5Rcreate_object() time and translate at capture) is not
 *              what is running here -- both were built, both hit the same
 *              crash during end_step()'s replay, and both were abandoned;
 *              see docs/dev-plan.md's reference-support section for the
 *              full account. A reference nested inside a compound or array
 *              still IS rejected: translating one at some byte offset inside
 *              a struct would mean rewriting the buffer member by member,
 *              which nothing here does.
 *
 * Return:      Success:    TRUE/FALSE -- whether type_id (or a member of it,
 *                          for compound/array types) is unsafe to capture
 *              Failure:    -1 (an H5T call itself failed)
 *-------------------------------------------------------------------------
 */
static htri_t
H5VL__stream_type_unsafe_to_capture(hid_t type_id)
{
    return H5VL__stream_type_unsafe_to_capture_1(type_id, true);
} /* end H5VL__stream_type_unsafe_to_capture() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_type_vl_kind
 *
 * Purpose:     Which variable-length shape type_id is, for the deep-
 *              serialization capture path -- and only for shapes that path
 *              actually handles at the top level of a write.
 *
 *              An H5T_VLEN whose base type is itself variable-length
 *              (VL-of-VL, or VL of a compound containing one) reports NONE
 *              rather than SEQ, so it stays on the reject path: serializing
 *              it means recursing per element into a nested layout this
 *              increment does not walk. A VL nested *inside* a compound is
 *              likewise still rejected, by H5VL__stream_type_unsafe_to_
 *              capture_1()'s top_level flag rather than here.
 *
 * Return:      One of H5VL_STREAM_VL_{NONE,SEQ,STR}; NONE on any H5T error
 *              too, which simply routes to the ordinary reject/memcpy path.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_type_vl_kind(hid_t type_id)
{
    H5T_class_t cls = H5Tget_class(type_id);

    if (cls == H5T_STRING)
        return (H5Tis_variable_str(type_id) > 0) ? H5VL_STREAM_VL_STR : H5VL_STREAM_VL_NONE;

    if (cls == H5T_VLEN) {
        hid_t  base = H5Tget_super(type_id);
        htri_t base_unsafe;

        if (base < 0)
            return H5VL_STREAM_VL_NONE;
        /* Reuse the existing recursive guard to answer "is the base itself
         * self-contained bytes?" -- checked as a non-top-level type, so a
         * base that is VL or a reference correctly disqualifies it. */
        base_unsafe = H5VL__stream_type_unsafe_to_capture_1(base, false);
        H5Tclose(base);
        return (base_unsafe == 0) ? H5VL_STREAM_VL_SEQ : H5VL_STREAM_VL_NONE;
    }

    return H5VL_STREAM_VL_NONE;
} /* end H5VL__stream_type_vl_kind() */

/* The VL wire form's length tag is written and read as explicit
 * little-endian, byte at a time, rather than memcpy'd from a uint64_t.
 *
 * A raw memcpy stores the host's own byte order, which makes the payload
 * unreadable on a host of the opposite endianness -- every tag comes back
 * byte-swapped, so lengths are nonsense and the data either fails the bounds
 * check or decodes as garbage. Nothing else in the manifest has that
 * problem: FlatBuffers is little-endian by specification, and the
 * H5Tencode/H5Sencode2/H5Pencode2 blobs are HDF5's own portable encodings.
 * This tag was the one hand-rolled binary field, so it is the one that had
 * to be pinned down. Little-endian is chosen to match FlatBuffers rather
 * than for any property of its own. */
static void
H5VL__stream_put_u64le(uint8_t *dst, uint64_t v)
{
    int i;

    for (i = 0; i < 8; i++)
        dst[i] = (uint8_t)((v >> (8 * i)) & 0xff);
}

static uint64_t
H5VL__stream_get_u64le(const uint8_t *src)
{
    uint64_t v = 0;
    int      i;

    for (i = 0; i < 8; i++)
        v |= (uint64_t)src[i] << (8 * i);
    return v;
}

#ifdef VOL_STREAM_HAVE_MERCURY
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_vl_flatten
 *
 * Purpose:     A subscriber's decode of a pushed variable-length object:
 *              count elements of H5VL__stream_vl_serialize()'s form, turned
 *              back into hvl_t or char * values -- in ONE allocation, the
 *              pointer array first and the bytes it points to after it, so
 *              the caller of H5Fget_subscribed_data() still frees the
 *              buffer with a single free(). *out_size is the pointer
 *              array's size (count * the element size), matching what a
 *              fixed-size push reports.
 *
 * Return:      0 on success, -1 on a malformed payload or a type that is
 *              not variable-length
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_vl_flatten(const uint8_t *type_enc, size_t type_enc_len, const uint8_t *src, size_t src_len,
                        uint64_t count, void **out, size_t *out_size)
{
    hid_t    type = H5I_INVALID_HID, base = H5I_INVALID_HID;
    int      kind;
    size_t   elem, base_size = 1, off = 0, total = 0, i;
    uint8_t *block = NULL, *data;
    herr_t   ret_value = -1;

    if (!type_enc || !src || !out || !out_size || (type = H5Tdecode2(type_enc, type_enc_len)) < 0)
        return -1;
    if ((kind = H5VL__stream_type_vl_kind(type)) == H5VL_STREAM_VL_NONE)
        goto done;
    if (kind == H5VL_STREAM_VL_SEQ) {
        if ((base = H5Tget_super(type)) < 0 || (base_size = H5Tget_size(base)) == 0)
            goto done;
        elem = sizeof(hvl_t);
    }
    else
        elem = sizeof(char *);

    /* Pass 1: validate and size. */
    for (i = 0; i < count; i++) {
        uint64_t tag;

        if (src_len - off < 8)
            goto done;
        tag = H5VL__stream_get_u64le(src + off);
        off += 8;
        if (tag > 0) {
            if (tag - 1 > src_len - off || (kind == H5VL_STREAM_VL_SEQ && (tag - 1) % base_size != 0))
                goto done;
            total += (size_t)(tag - 1) + (kind == H5VL_STREAM_VL_STR ? 1 : 0);
            off += (size_t)(tag - 1);
        }
    }
    if (NULL == (block = (uint8_t *)malloc((size_t)count * elem + total + 1)))
        goto done;

    /* Pass 2: fill the pointer array, and the bytes after it. */
    data = block + (size_t)count * elem;
    for (off = 0, i = 0; i < count; i++) {
        uint64_t tag = H5VL__stream_get_u64le(src + off);
        size_t   n   = tag > 0 ? (size_t)(tag - 1) : 0;

        off += 8;
        if (kind == H5VL_STREAM_VL_SEQ) {
            hvl_t *v = &((hvl_t *)(void *)block)[i];

            v->len = tag > 0 ? n / base_size : 0;
            v->p   = tag > 0 ? data : NULL;
        }
        else
            ((char **)(void *)block)[i] = tag > 0 ? (char *)data : NULL;
        if (tag > 0) {
            memcpy(data, src + off, n);
            data += n;
            if (kind == H5VL_STREAM_VL_STR)
                *data++ = '\0';
        }
        off += n;
    }
    *out      = block;
    *out_size = (size_t)count * elem;
    block     = NULL;
    ret_value = 0;

done:
    free(block);
    if (base >= 0)
        H5Tclose(base);
    H5Tclose(type);
    return ret_value;
} /* end H5VL__stream_vl_flatten() */
#endif /* VOL_STREAM_HAVE_MERCURY */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_vl_serialize
 *
 * Purpose:     Deep-serialize a variable-length write buffer into bytes a
 *              manifest can carry -- dev-plan.md Decision #4's "VL data via
 *              deep serialization", the last piece of it to be built.
 *
 *              A VL buffer is not self-contained: H5T_VLEN is an array of
 *              hvl_t {len, pointer} and a VL string is an array of char *,
 *              with the actual bytes living wherever the application put
 *              them. The application is free to reclaim those the moment
 *              H5Dwrite() returns, but this connector replays the write
 *              later, from end_step() -- so the pointers must be followed
 *              *now* and the pointed-to bytes copied, not captured as
 *              addresses. (Capturing them verbatim is exactly the silent-
 *              corruption bug H5VL__stream_type_unsafe_to_capture() was
 *              added to block.)
 *
 *              Wire form, per element, back to back:
 *                  [uint64 tag][tag-1 bytes of payload]
 *              where tag == 0 means a NULL pointer and tag == n+1 means n
 *              bytes follow. The +1 bias is what keeps NULL distinguishable
 *              from a legitimately empty sequence or "" string -- different
 *              values that HDF5 round-trips differently.
 *
 * Return:      0 on success (*out_buf malloc'd, caller frees), -1 otherwise
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_vl_serialize(const void *buf, size_t count, hid_t type_id, int kind, uint8_t **out_buf,
                          size_t *out_len)
{
    uint8_t *acc       = NULL;
    size_t   acc_len   = 0;
    size_t   base_size = 0;
    size_t   i;

    if (!buf || !out_buf || !out_len || kind == H5VL_STREAM_VL_NONE)
        return -1;

    if (kind == H5VL_STREAM_VL_SEQ) {
        hid_t base = H5Tget_super(type_id);

        if (base < 0)
            return -1;
        base_size = H5Tget_size(base);
        H5Tclose(base);
        if (base_size == 0)
            return -1;
    }

    for (i = 0; i < count; i++) {
        const void *src    = NULL;
        size_t      nbytes = 0;
        uint64_t    tag;
        uint8_t    *grown;

        if (kind == H5VL_STREAM_VL_SEQ) {
            const hvl_t *v = &((const hvl_t *)buf)[i];

            if (v->p) {
                src    = v->p;
                nbytes = v->len * base_size;
            }
        }
        else {
            const char *s = ((const char *const *)buf)[i];

            if (s) {
                src    = s;
                nbytes = strlen(s);
            }
        }

        tag = src ? (uint64_t)nbytes + 1 : 0;

        if (NULL == (grown = (uint8_t *)realloc(acc, acc_len + sizeof(tag) + nbytes))) {
            free(acc);
            return -1;
        }
        acc = grown;
        H5VL__stream_put_u64le(acc + acc_len, tag);
        acc_len += sizeof(tag);
        if (nbytes > 0) {
            memcpy(acc + acc_len, src, nbytes);
            acc_len += nbytes;
        }
    }

    *out_buf = acc;
    *out_len = acc_len;
    return 0;
} /* end H5VL__stream_vl_serialize() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_vl_deserialize
 *
 * Purpose:     Rebuild a real, writable VL buffer from what
 *              H5VL__stream_vl_serialize() produced, so replay can hand it
 *              to H5VLdataset_write()/H5VLattr_write(). Every element's
 *              bytes get a fresh allocation this connector owns; HDF5
 *              copies them during the write, so H5VL__stream_vl_free()
 *              releases them immediately afterwards rather than leaving
 *              them for H5Treclaim() (which is the *application's* contract
 *              for buffers it supplied, not this one).
 *
 *              VL strings are NUL-terminated on reconstruction -- the wire
 *              form carries an explicit length rather than relying on the
 *              terminator, but H5Dwrite() of a VL string still expects real
 *              C strings.
 *
 * Return:      0 on success (*out_buf malloc'd; release with
 *              H5VL__stream_vl_free()), -1 otherwise
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_vl_deserialize(const uint8_t *bytes, size_t len, size_t count, hid_t type_id, int kind,
                            void **out_buf)
{
    const uint8_t *p         = bytes;
    const uint8_t *end       = bytes + len;
    void          *arr       = NULL;
    size_t         base_size = 0;
    size_t         i         = 0;

    if (!bytes || !out_buf || kind == H5VL_STREAM_VL_NONE)
        return -1;

    if (kind == H5VL_STREAM_VL_SEQ) {
        hid_t base = H5Tget_super(type_id);

        if (base < 0)
            return -1;
        base_size = H5Tget_size(base);
        H5Tclose(base);
        if (base_size == 0)
            return -1;
    }

    if (NULL ==
        (arr = calloc(count ? count : 1, kind == H5VL_STREAM_VL_SEQ ? sizeof(hvl_t) : sizeof(char *))))
        return -1;

    for (; i < count; i++) {
        uint64_t tag;
        size_t   nbytes;

        if ((size_t)(end - p) < sizeof(tag))
            goto error;
        tag = H5VL__stream_get_u64le(p);
        p += sizeof(tag);

        if (tag == 0) /* NULL pointer -- calloc already left it that way */
            continue;

        nbytes = (size_t)(tag - 1);
        if ((size_t)(end - p) < nbytes)
            goto error;

        /* A well-formed manifest always has nbytes as an exact multiple of
         * base_size -- H5VL__stream_vl_serialize() only ever writes whole
         * elements. A remainder here means the manifest bytes are corrupt;
         * reject rather than silently dropping the trailing partial element
         * from v->len while still holding all nbytes bytes in v->p. */
        if (kind == H5VL_STREAM_VL_SEQ && (nbytes % base_size != 0))
            goto error;

        if (kind == H5VL_STREAM_VL_SEQ) {
            hvl_t *v = &((hvl_t *)arr)[i];

            if (NULL == (v->p = malloc(nbytes ? nbytes : 1)))
                goto error;
            memcpy(v->p, p, nbytes);
            v->len = nbytes / base_size;
        }
        else {
            char **s = &((char **)arr)[i];

            if (NULL == (*s = (char *)malloc(nbytes + 1)))
                goto error;
            memcpy(*s, p, nbytes);
            (*s)[nbytes] = '\0';
        }
        p += nbytes;
    }

    *out_buf = arr;
    return 0;

error:
    /* Release only what was built so far. */
    while (i-- > 0) {
        if (kind == H5VL_STREAM_VL_SEQ)
            free(((hvl_t *)arr)[i].p);
        else
            free(((char **)arr)[i]);
    }
    free(arr);
    return -1;
} /* end H5VL__stream_vl_deserialize() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_vl_free
 *
 * Purpose:     Release a buffer H5VL__stream_vl_deserialize() built,
 *              including each element's own allocation. Safe on NULL.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_vl_free(void *buf, size_t count, int kind)
{
    size_t i;

    if (!buf)
        return;
    for (i = 0; i < count; i++) {
        if (kind == H5VL_STREAM_VL_SEQ)
            free(((hvl_t *)buf)[i].p);
        else
            free(((char **)buf)[i]);
    }
    free(buf);
} /* end H5VL__stream_vl_free() */

/*-------------------------------------------------------------------------
 * H5Tencode/H5Sencode2/H5Pencode2 all use a two-call size-then-fill idiom,
 * with slightly different signatures (H5Tencode takes no fapl; H5Sencode2
 * and H5Pencode2 do). Wrapping each lets H5VL__stream_replay_step() below
 * read as the entry-by-entry replay logic it is.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_encode_type(hid_t type_id, uint8_t **buf, size_t *len)
{
    size_t nalloc = 0;

    if (H5Tencode(type_id, NULL, &nalloc) < 0)
        return -1;
    if (NULL == (*buf = (uint8_t *)malloc(nalloc)))
        return -1;
    if (H5Tencode(type_id, *buf, &nalloc) < 0) {
        free(*buf);
        *buf = NULL;
        return -1;
    }
    *len = nalloc;
    return 0;
} /* end H5VL__stream_encode_type() */

static herr_t
H5VL__stream_encode_space(hid_t space_id, uint8_t **buf, size_t *len)
{
    size_t nalloc = 0;

    if (H5Sencode2(space_id, NULL, &nalloc, H5P_DEFAULT) < 0)
        return -1;
    if (NULL == (*buf = (uint8_t *)malloc(nalloc)))
        return -1;
    if (H5Sencode2(space_id, *buf, &nalloc, H5P_DEFAULT) < 0) {
        free(*buf);
        *buf = NULL;
        return -1;
    }
    *len = nalloc;
    return 0;
} /* end H5VL__stream_encode_space() */

static herr_t
H5VL__stream_encode_dcpl(hid_t dcpl_id, uint8_t **buf, size_t *len)
{
    size_t nalloc = 0;

    if (H5Pencode2(dcpl_id, NULL, &nalloc, H5P_DEFAULT) < 0)
        return -1;
    if (NULL == (*buf = (uint8_t *)malloc(nalloc)))
        return -1;
    if (H5Pencode2(dcpl_id, *buf, &nalloc, H5P_DEFAULT) < 0) {
        free(*buf);
        *buf = NULL;
        return -1;
    }
    *len = nalloc;
    return 0;
} /* end H5VL__stream_encode_dcpl() */

#ifdef VOL_STREAM_HAVE_MERCURY
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_scratch_fapl
 *
 * Purpose:     A FAPL for one of this connector's own throwaway in-memory
 *              files -- the temporary datasets the precision paths build to
 *              run a filter pipeline (H5VL__stream_refilter_for_subscriber()
 *              and H5VL__stream_unfilter_pushed_data()).
 *
 *              The H5Pset_vol() is the load-bearing line, and its absence was
 *              a real bug rather than a missing nicety. H5Pset_fapl_core()
 *              sets the VFD; it says nothing about the VOL, and a fresh
 *              H5P_FILE_ACCESS carries whatever HDF5 installed as the process
 *              default at library init -- which is vol-stream itself whenever
 *              the connector was loaded through HDF5_VOL_CONNECTOR, the
 *              plugin usage README.md documents as the no-application-changes
 *              path. Measured directly, not reasoned about: a fresh FAPL
 *              reports VOL value 0 (native) with the variable unset and 1091
 *              (this connector) with it set.
 *
 *              Without the pin, these scratch files recursed straight back
 *              into this connector from inside a replay already in progress:
 *              a second H5VL_stream_file_state_t, and -- since this path is
 *              only reachable with the transport up, so VOL_STREAM_NA is
 *              necessarily set -- a second vs_tr_start()/margo_init() per
 *              refilter call plus a real "<name>.vsgroup" sidecar written to
 *              the working directory, which is precisely what
 *              backing_store = false is supposed to make impossible.
 *
 *              Invisible to the test suite because almost every test program
 *              registers the connector explicitly (H5VL_stream_register() +
 *              H5Pset_vol()), which leaves the process default native.
 *
 * Return:      Success:    New FAPL (caller closes it)
 *              Failure:    H5I_INVALID_HID
 *-------------------------------------------------------------------------
 */
static hid_t
H5VL__stream_scratch_fapl(void)
{
    hid_t fapl;

    if ((fapl = H5Pcreate(H5P_FILE_ACCESS)) < 0)
        return H5I_INVALID_HID;

    if (H5Pset_vol(fapl, H5VL_NATIVE, NULL) < 0 || H5Pset_fapl_core(fapl, 1 << 20, false) < 0) {
        H5Pclose(fapl);
        return H5I_INVALID_HID;
    }

    return fapl;
} /* end H5VL__stream_scratch_fapl() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_scratch_name
 *
 * Purpose:     A name for one of those scratch files that no other live
 *              scratch file in this process can collide with.
 *
 *              backing_store = false keeps the bytes off disk, but the NAME
 *              is still registered in HDF5's open-file table, so a fixed
 *              string means a second H5Fcreate() of it while the first is
 *              still open simply fails. Reachable today: a process that is
 *              both writer and reader, or a reader draining
 *              H5Fget_subscribed_data() from more than one thread. The
 *              failure was silent and worse on the receiving side, where a
 *              failed unfilter hands back raw filtered bytes while reporting
 *              success -- breaking H5Fget_subscribed_data()'s documented
 *              promise that it always returns decoded values.
 *
 *              pid + a monotone counter is enough: the file never outlives
 *              the call, so uniqueness only has to hold among concurrently
 *              open ones.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_scratch_name(const char *role, char *out, size_t out_len)
{
    static unsigned long counter = 0;

    snprintf(out, out_len, "vol_stream_%s_tmp_%ld_%lu.h5", role, (long)getpid(), counter++);
} /* end H5VL__stream_scratch_name() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_debug_refilter / H5VL__stream_debug_predicate
 *
 * Purpose:     The two opt-in diagnostics, resolved once instead of on every
 *              call. Both used to call getenv() from inside the
 *              per-subscriber, per-run push loop -- a environment scan per
 *              element batch, on the writer's critical path, to decide
 *              whether to print nothing.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_debug_refilter(void)
{
    static int resolved = 0, on = 0;

    if (!resolved) {
        on       = (getenv("VOL_STREAM_DEBUG_REFILTER") != NULL);
        resolved = 1;
    }
    return on;
} /* end H5VL__stream_debug_refilter() */

static int
H5VL__stream_debug_predicate(void)
{
    static int resolved = 0, on = 0;

    if (!resolved) {
        on       = (getenv("VOL_STREAM_DEBUG_PREDICATE") != NULL);
        resolved = 1;
    }
    return on;
} /* end H5VL__stream_debug_predicate() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_convert_for_subscriber
 *
 * Purpose:     vs_tr_convert_fn's implementation: deliver a subscriber its
 *              data as the datatype IT asked for rather than the dataset's
 *              own -- a viz client taking 4-byte float from a double field.
 *
 *              This is the differentiator the RFC calls "free type
 *              conversion" doing real work: H5Tconvert() is HDF5's own
 *              engine, so any legal conversion works (narrowing,
 *              widening, byte-order, integer/float) without this connector
 *              knowing anything about the types involved.
 *
 *              Converts in place in a scratch buffer sized for the LARGER
 *              of the two types, which is what H5Tconvert() requires --
 *              for the narrowing case that means the source size, and the
 *              first count*dst_size bytes hold the result afterward.
 *
 * Return:      0 on success, with *out_buf (malloc'd, caller frees) and
 *              *out_elem_size set; -1 to decline, on which the caller
 *              sends the dataset's own representation unchanged.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_convert_for_subscriber(const void *raw_buf, uint64_t count, const uint8_t *src_type_enc,
                                    uint64_t src_type_enc_len, const uint8_t *dst_type_enc,
                                    uint64_t dst_type_enc_len, void **out_buf, uint64_t *out_elem_size)
{
    hid_t   src = H5I_INVALID_HID, dst = H5I_INVALID_HID;
    size_t  ssz, dsz, wide;
    void   *scratch   = NULL;
    int     ret_value = -1;

    if (!raw_buf || !src_type_enc || !dst_type_enc || !out_buf || !out_elem_size || count == 0)
        return -1;

    if ((src = H5Tdecode2(src_type_enc, (size_t)src_type_enc_len)) < 0)
        goto done;
    if ((dst = H5Tdecode2(dst_type_enc, (size_t)dst_type_enc_len)) < 0)
        goto done;

    if (0 == (ssz = H5Tget_size(src)) || 0 == (dsz = H5Tget_size(dst)))
        goto done;

    /* Same type: nothing to do, and saying so lets the caller skip the copy
     * rather than paying for an identity conversion on every write. */
    if (H5Tequal(src, dst) > 0)
        goto done;

    wide = (ssz > dsz) ? ssz : dsz;
    if (count > (uint64_t)(SIZE_MAX / wide))
        goto done;
    if (NULL == (scratch = malloc((size_t)count * wide)))
        goto done;
    memcpy(scratch, raw_buf, (size_t)count * ssz);

    if (H5Tconvert(src, dst, (size_t)count, scratch, NULL, H5P_DATASET_XFER_DEFAULT) < 0)
        goto done;

    *out_buf       = scratch;
    *out_elem_size = (uint64_t)dsz;
    scratch        = NULL;
    ret_value      = 0;

done:
    free(scratch);
    if (src >= 0)
        H5Tclose(src);
    if (dst >= 0)
        H5Tclose(dst);
    return ret_value;
} /* end H5VL__stream_convert_for_subscriber() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_refilter_zero_copy
 *
 * Purpose:     M8.5.1, the chunk-level fast path behind
 *              H5VL__stream_refilter_for_subscriber(). Serve a subscriber
 *              straight from the already-filtered chunk that replay just
 *              wrote, instead of rebuilding an identical throwaway dataset
 *              and re-running the same filter pipeline over the same bytes
 *              to arrive at the same answer. This is dev-plan.md's
 *              "FilteredChunks" idea applied where it actually pays off
 *              first: the writer already holds a real, chunked, filtered
 *              dataset by this point in replay, so no new capture machinery
 *              is needed to reach it.
 *
 *              Only taken when it is provably equivalent to the slow path.
 *              All of these must hold, and any one failing simply declines:
 *
 *              - The subscriber's DCPL and the dataset's own write-time DCPL
 *                have identical filter pipelines (H5Pequal on the decoded
 *                property lists -- which compares chunking too, so a
 *                subscriber asking for a different chunk shape correctly
 *                falls through rather than being silently served the
 *                dataset's shape instead).
 *              - The push covers the whole dataset, starting at element 0.
 *                A partial overlap would need the chunk grid walked and
 *                per-chunk intersection computed; dev-plan.md's own rule is
 *                that partial writes degrade to Raw, and that is what
 *                declining here does.
 *              - The extent is exactly one chunk. The slow path always
 *                produces a single whole-extent chunk, and the receiving
 *                side (H5VL__stream_unfilter_pushed_data()) assumes exactly
 *                that, so serving multiple chunks would need a wire-format
 *                change this increment deliberately does not make.
 *
 *              raw_buf/elem_size are used only to confirm the push really
 *              is the whole dataset; the bytes sent come from the dataset.
 *
 * Return:      0 if served zero-copy (*out_buf malloc'd, caller frees),
 *              -1 to decline -- never fatal, the caller falls back.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_refilter_zero_copy(const void *raw_buf, uint64_t elem_size, uint64_t count,
                                const uint8_t *dcpl_enc, uint64_t dcpl_enc_len,
                                const uint8_t *native_dcpl_enc, uint64_t native_dcpl_enc_len,
                                void *native_ctx, void **out_buf, uint64_t *out_len,
                                uint32_t *out_filter_mask)
{
    H5VL_stream_native_chunk_ctx_t *ctx  = (H5VL_stream_native_chunk_ctx_t *)native_ctx;
    hid_t                           sub  = H5I_INVALID_HID, nat = H5I_INVALID_HID;
    hsize_t                         chunk_dims[H5S_MAX_RANK];
    hsize_t                         chunk_offset[H5S_MAX_RANK];
    void                           *filtered = NULL;
    unsigned                        mask     = 0;
    haddr_t                         addr;
    hsize_t                         chunk_size = 0;
    int                             rank, r;
    int                             ret_value = -1;

    (void)raw_buf;

    if (!ctx || !ctx->under_dset)
        return -1;
    /* No native DCPL to compare against means the caller is telling us this
     * fast path cannot apply -- which is how a datatype-narrowed push opts
     * out: the bytes stored in the real object are the dataset's own wide
     * type, not what this subscriber asked for. */
    if (!native_dcpl_enc || native_dcpl_enc_len == 0)
        return -1;
    /* Whole-dataset pushes only -- see the partial-overlap note above. */
    if (ctx->write_start != 0 || ctx->total_elems != count || elem_size == 0)
        return -1;

    if ((sub = H5Pdecode(dcpl_enc)) < 0)
        goto done;
    if ((nat = H5Pdecode(native_dcpl_enc)) < 0)
        goto done;

    /* The equivalence test. H5Pequal covers the filter pipeline *and* the
     * chunk dimensions, which is exactly the pair that has to match for the
     * dataset's own stored bytes to be what this subscriber asked for. */
    if (H5Pequal(sub, nat) <= 0)
        goto done;

    if (H5Pget_layout(nat) != H5D_CHUNKED)
        goto done;
    if ((rank = H5Pget_chunk(nat, H5S_MAX_RANK, chunk_dims)) < 0)
        goto done;

    /* Single-chunk extents only, matching what the receiving side expects. */
    {
        hsize_t chunk_elems = 1;

        for (r = 0; r < rank; r++) {
            chunk_elems *= chunk_dims[r];
            chunk_offset[r] = 0;
        }
        if (chunk_elems != (hsize_t)count)
            goto done;
    }

    /* Native-connector optional ops rather than H5Dget_chunk_info_by_coord()/
     * H5Dread_chunk2(): those need an hid_t, and the only way to get one for
     * an under-VOL object hands back an owning reference (see the ctx
     * struct's comment). These take the object directly. A non-native under
     * connector simply fails the call and the caller falls back. */
    {
        H5VL_optional_args_t                args;
        H5VL_native_dataset_optional_args_t dset_args;

        memset(&dset_args, 0, sizeof(dset_args));
        dset_args.get_chunk_info_by_coord.offset      = chunk_offset;
        dset_args.get_chunk_info_by_coord.filter_mask = &mask;
        dset_args.get_chunk_info_by_coord.addr        = &addr;
        dset_args.get_chunk_info_by_coord.size        = &chunk_size;

        args.op_type = H5VL_NATIVE_DATASET_GET_CHUNK_INFO_BY_COORD;
        args.args    = &dset_args;

        if (H5VLdataset_optional(ctx->under_dset, ctx->under_vol_id, &args, H5P_DATASET_XFER_DEFAULT,
                                 NULL) < 0)
            goto done;
    }
    if (chunk_size == 0)
        goto done;
    if (NULL == (filtered = malloc((size_t)chunk_size)))
        goto done;
    {
        H5VL_optional_args_t                args;
        H5VL_native_dataset_optional_args_t dset_args;
        size_t                              buf_size = (size_t)chunk_size;

        memset(&dset_args, 0, sizeof(dset_args));
        dset_args.chunk_read.offset   = chunk_offset;
        dset_args.chunk_read.filters  = (uint32_t)mask;
        dset_args.chunk_read.buf      = filtered;
        dset_args.chunk_read.buf_size = &buf_size;

        args.op_type = H5VL_NATIVE_DATASET_CHUNK_READ;
        args.args    = &dset_args;

        if (H5VLdataset_optional(ctx->under_dset, ctx->under_vol_id, &args, H5P_DATASET_XFER_DEFAULT,
                                 NULL) < 0)
            goto done;
    }

    /* Same diagnostic the slow path emits, so a test can tell the two apart
     * (and confirm the fast path is the one that ran) rather than only
     * seeing that some re-filtering happened. */
    if (H5VL__stream_debug_refilter())
        fprintf(stderr, "  refilter  raw=%llu filtered=%llu bytes (zero-copy)\n",
                (unsigned long long)(elem_size * count), (unsigned long long)chunk_size);

    *out_buf         = filtered;
    *out_len         = (uint64_t)chunk_size;
    *out_filter_mask = (uint32_t)mask;
    filtered         = NULL;
    ret_value        = 0;

done:
    free(filtered);
    if (sub >= 0)
        H5Pclose(sub);
    if (nat >= 0)
        H5Pclose(nat);
    return ret_value;
} /* end H5VL__stream_refilter_zero_copy() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_refilter_for_subscriber
 *
 * Purpose:     M8.5 precision: vs_tr_refilter_fn's implementation (see that
 *              typedef's comment in tr_mercury.h) -- run raw_buf through a
 *              subscriber's own requested filter pipeline before it goes on
 *              the wire. HDF5 has no public "apply this filter pipeline to
 *              a buffer" call outside ordinary dataset I/O, so this builds
 *              a throwaway in-memory dataset (H5FD_CORE, backing_store =
 *              false -- nothing ever touches disk) using the subscriber's
 *              own decoded DCPL, writes raw_buf into it (H5Dwrite() applies
 *              the filters), then pulls the resulting *filtered* bytes back
 *              out directly via H5Dread_chunk2() (bypasses the chunk cache
 *              and decompression -- the whole point).
 *
 *              Always forces a single chunk spanning the whole extent it is
 *              handed, so exactly one H5Dget_chunk_info_by_coord()/
 *              H5Dread_chunk2() pair always suffices. A subscriber's
 *              chunk-size preference is honored one level up, as the
 *              chunk's element count: the caller first splits the run into
 *              slices of that size (H5VL__stream_refilter_shape_for_subscriber()) and
 *              calls this once per slice.
 *              H5VL__stream_unfilter_pushed_data() undoes this on the
 *              receiving end.
 *
 * Return:      0 on success, -1 to fall back to sending this subscriber
 *              raw, unfiltered bytes instead (not a fatal error to the
 *              caller -- see vs_tr_refilter_fn's own comment).
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_refilter_for_subscriber(const void *raw_buf, uint64_t elem_size, uint64_t count,
                                       const uint8_t *dcpl_enc, uint64_t dcpl_enc_len, const uint8_t *type_enc,
                                       uint64_t type_enc_len, const uint8_t *native_dcpl_enc,
                                       uint64_t native_dcpl_enc_len, void *native_ctx, void **out_buf,
                                       uint64_t *out_len, uint32_t *out_filter_mask)
{
    hid_t    dcpl = -1, type = -1, space = -1, fapl = -1, fid = -1, ds = -1;
    hsize_t  dims[1];
    hsize_t  chunk_offset[1] = {0};
    void    *filtered = NULL;
    unsigned chunk_filter_mask = 0;
    haddr_t  addr;
    hsize_t  chunk_size = 0;
    char     scratch[64];
    int      ret_value = -1;

    if (count == 0 || !dcpl_enc || dcpl_enc_len == 0 || !type_enc || type_enc_len == 0)
        return -1;

    /* M8.5.1 zero-copy fast path: when this subscriber's requested pipeline
     * is the one the data was *already* written under, the compressed bytes
     * it wants exist verbatim in the real dataset that replay just wrote --
     * so read them straight out instead of rebuilding an identical throwaway
     * dataset and re-running the same filters over the same input to get the
     * same answer. Declining here is always safe: everything below still
     * produces a correct result, just more expensively. */
    if (native_ctx && native_dcpl_enc && native_dcpl_enc_len > 0 &&
        0 == H5VL__stream_refilter_zero_copy(raw_buf, elem_size, count, dcpl_enc, dcpl_enc_len,
                                             native_dcpl_enc, native_dcpl_enc_len, native_ctx, out_buf,
                                             out_len, out_filter_mask))
        return 0;

    if ((dcpl = H5Pdecode(dcpl_enc)) < 0)
        goto done;
    if ((type = H5Tdecode2(type_enc, (size_t)type_enc_len)) < 0)
        goto done;

    dims[0] = (hsize_t)count;
    if ((space = H5Screate_simple(1, dims, NULL)) < 0)
        goto done;
    if (H5Pset_chunk(dcpl, 1, dims) < 0)
        goto done;

    if ((fapl = H5VL__stream_scratch_fapl()) < 0)
        goto done;
    H5VL__stream_scratch_name("refilter", scratch, sizeof(scratch));
    if ((fid = H5Fcreate(scratch, H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) < 0)
        goto done;
    if ((ds = H5Dcreate2(fid, "d", type, space, H5P_DEFAULT, dcpl, H5P_DEFAULT)) < 0)
        goto done;
    if (H5Dwrite(ds, type, H5S_ALL, H5S_ALL, H5P_DEFAULT, raw_buf) < 0)
        goto done;
    if (H5Dflush(ds) < 0)
        goto done;

    if (H5Dget_chunk_info_by_coord(ds, chunk_offset, &chunk_filter_mask, &addr, &chunk_size) < 0)
        goto done;
    if (chunk_size == 0)
        goto done;
    if (NULL == (filtered = malloc((size_t)chunk_size)))
        goto done;
    {
        size_t buf_size = (size_t)chunk_size;
        uint32_t filters32 = (uint32_t)chunk_filter_mask;

        if (H5Dread_chunk2(ds, H5P_DEFAULT, chunk_offset, &filters32, filtered, &buf_size) < 0)
            goto done;
        chunk_filter_mask = (unsigned)filters32;
    }

    /* Diagnostic only, gated the same opt-in-env-var way as VOL_STREAM_
     * DEBUG_PMI_ENV (test/t_parallel.c): real, observable evidence a test
     * can check that precision re-filtering actually ran and actually
     * changed the wire size, since H5Fget_subscribed_data() itself always
     * hands back decoded values regardless -- transparent by design, so
     * there is no other way for a caller to see this happened. */
    if (H5VL__stream_debug_refilter()) {
        /* The pipeline's leading filter id, so a reader of this log can tell
         * WHICH subscriber a line belongs to. Without it several subscribers
         * requesting different pipelines over the same selection produce
         * indistinguishable lines, and the only way to attribute bytes is to
         * run them one at a time. 0 means "no filter in the DCPL", which is
         * a legal request and not an error. */
        H5Z_filter_t fid0    = 0;
        int          nfilt   = H5Pget_nfilters(dcpl);

        if (nfilt > 0) {
            unsigned flags  = 0;
            size_t   nelmts = 0;

            fid0 = H5Pget_filter2(dcpl, 0, &flags, &nelmts, NULL, 0, NULL, NULL);
        }
        fprintf(stderr, "  refilter  filter=%d raw=%llu filtered=%llu bytes\n", (int)fid0,
                (unsigned long long)(elem_size * count), (unsigned long long)chunk_size);
    }

    *out_buf         = filtered;
    *out_len         = (uint64_t)chunk_size;
    *out_filter_mask = (uint32_t)chunk_filter_mask;
    filtered         = NULL;
    ret_value        = 0;

done:
    free(filtered);
    if (ds >= 0)
        H5Dclose(ds);
    if (fid >= 0)
        H5Fclose(fid);
    if (fapl >= 0)
        H5Pclose(fapl);
    if (space >= 0)
        H5Sclose(space);
    if (type >= 0)
        H5Tclose(type);
    if (dcpl >= 0)
        H5Pclose(dcpl);
    return ret_value;
} /* end H5VL__stream_refilter_for_subscriber() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_refilter_shape_for_subscriber
 *
 * Purpose:     M8.5 follow-up: vs_tr_refilter_shape_fn's implementation --
 *              see that typedef's comment in tr_mercury.h for the full
 *              design. Decodes the subscriber's own dcpl_enc just far
 *              enough to answer one question: did they ask for real
 *              chunking (H5D_CHUNKED layout), and is that chunk's element
 *              count -- the product of its dimensions, at any rank --
 *              smaller than the run tr_mercury.c is about to push? If so,
 *              the caller splits the run into that many elements per RPC instead of pushing it as one chunk
 *              spanning the whole run; H5VL__stream_refilter_for_
 *              subscriber() itself needs no change at all, since a smaller
 *              count handed to it already produces a correctly-sized
 *              single chunk (the same "spanning the run" behavior, just
 *              applied to a smaller run).
 *
 *              0 (no split) covers every case that must not split: no
 *              dcpl_enc, a dcpl_enc that fails to decode, an unchunked
 *              layout, or a requested chunk shape >= count -- every one of
 *              this connector's current tests requests a chunk shape equal
 *              to the whole run/extent (test/t_precision.c, test/t_
 *              chunk_zerocopy.c), which is exactly the "no split" case, so
 *              this function is provably a no-op against every existing
 *              caller until a subscriber actually asks for something
 *              smaller.
 *
 * Return:      Elements per chunk if the subscriber's DCPL asks for a real
 *              chunk shape smaller than count; 0 otherwise (including any
 *              decode failure -- declining, not erroring, matches every
 *              other M8.5/M9 callback's "over-send rather than fail" rule).
 *-------------------------------------------------------------------------
 */
static uint64_t
H5VL__stream_refilter_shape_for_subscriber(const uint8_t *dcpl_enc, uint64_t dcpl_enc_len, uint64_t count,
                                            uint64_t elem_size)
{
    hid_t    dcpl = H5I_INVALID_HID;
    hsize_t  chunk_dims[H5S_MAX_RANK];
    uint64_t result = 0;

    (void)elem_size;

    if (!dcpl_enc || dcpl_enc_len == 0)
        return 0;
    if ((dcpl = H5Pdecode(dcpl_enc)) < 0)
        return 0;

    if (H5Pget_layout(dcpl) == H5D_CHUNKED) {
        /* A chunk of any rank is honored as its element count per push. A
         * push is a flat run, so that count is a real chunk of the dataset
         * when the chunk's trailing dimensions equal the dataset's (whole
         * rows), and otherwise a flat slice of the same size -- the size the
         * subscriber asked for, rather than silently the whole run. */
        int      rank  = H5Pget_chunk(dcpl, H5S_MAX_RANK, chunk_dims);
        uint64_t elems = rank > 0 ? 1 : 0;
        int      d;

        for (d = 0; d < rank && elems > 0; d++) {
            if (chunk_dims[d] == 0 || elems > UINT64_MAX / (uint64_t)chunk_dims[d])
                elems = 0; /* degenerate or overflowing: decline */
            else
                elems *= (uint64_t)chunk_dims[d];
        }
        if (elems > 0 && elems < count)
            result = elems;
    }

    H5Pclose(dcpl);
    return result;
} /* end H5VL__stream_refilter_shape_for_subscriber() */

/*-------------------------------------------------------------------------
 * M9, predicate pushdown.
 *
 * The wire form is this project's second hand-rolled encoding, after the VL
 * length tag -- so it follows that one's hard-won rule and writes its own
 * scalars explicitly little-endian rather than memcpy'ing host integers (see
 * dev-plan.md's cross-endian section for the bug that taught it). Everything
 * with an HDF5 encoder keeps using it: the constant's datatype travels as
 * H5Tencode() bytes, which is what lets a writer of different endianness or
 * word size convert the constant correctly instead of trusting the
 * subscriber's representation.
 *
 *   offset 0  u8      version (1)
 *   offset 1  u8      op (H5VL_stream_pred_op_t)
 *   offset 2  u16 LE  reserved, zero
 *   offset 4  u32 LE  type_enc length
 *   offset 8  u32 LE  value length
 *   offset 12          type_enc bytes, then value bytes
 *-------------------------------------------------------------------------
 */
#define H5VL_STREAM_PRED_VERSION 1
#define H5VL_STREAM_PRED_HDR     12

static void
H5VL__stream_put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
} /* end H5VL__stream_put_u16le() */

static void
H5VL__stream_put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
} /* end H5VL__stream_put_u32le() */

static uint32_t
H5VL__stream_get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
} /* end H5VL__stream_get_u32le() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_encode_predicate
 *
 * Purpose:     M9: pack (op, type, value) into the blob above, for
 *              H5Fsubscribe_predicate() to ship to the writer. Caller frees
 *              *buf.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_encode_predicate(H5VL_stream_pred_op_t op, hid_t type_id, const void *value, uint8_t **buf,
                              size_t *len)
{
    uint8_t *type_enc = NULL;
    size_t   type_len = 0;
    size_t   val_len;
    size_t   total;

    if (!buf || !len || !value)
        return -1;
    if (H5VL__stream_encode_type(type_id, &type_enc, &type_len) < 0)
        return -1;
    if (0 == (val_len = H5Tget_size(type_id))) {
        free(type_enc);
        return -1;
    }

    total = H5VL_STREAM_PRED_HDR + type_len + val_len;
    if (NULL == (*buf = (uint8_t *)malloc(total))) {
        free(type_enc);
        return -1;
    }

    (*buf)[0] = (uint8_t)H5VL_STREAM_PRED_VERSION;
    (*buf)[1] = (uint8_t)op;
    H5VL__stream_put_u16le(*buf + 2, 0);
    H5VL__stream_put_u32le(*buf + 4, (uint32_t)type_len);
    H5VL__stream_put_u32le(*buf + 8, (uint32_t)val_len);
    memcpy(*buf + H5VL_STREAM_PRED_HDR, type_enc, type_len);
    memcpy(*buf + H5VL_STREAM_PRED_HDR + type_len, value, val_len);
    *len = total;

    free(type_enc);
    return 0;
} /* end H5VL__stream_encode_predicate() */

static int
H5VL__stream_pred_match_ll(long long v, long long c, unsigned op)
{
    switch (op) {
        case H5VL_STREAM_PRED_LT:
            return v < c;
        case H5VL_STREAM_PRED_LE:
            return v <= c;
        case H5VL_STREAM_PRED_GT:
            return v > c;
        case H5VL_STREAM_PRED_GE:
            return v >= c;
        case H5VL_STREAM_PRED_EQ:
            return v == c;
        case H5VL_STREAM_PRED_NE:
            return v != c;
        default:
            return 0;
    }
} /* end H5VL__stream_pred_match_ll() */

static int
H5VL__stream_pred_match_d(double v, double c, unsigned op)
{
    switch (op) {
        case H5VL_STREAM_PRED_LT:
            return v < c;
        case H5VL_STREAM_PRED_LE:
            return v <= c;
        case H5VL_STREAM_PRED_GT:
            return v > c;
        case H5VL_STREAM_PRED_GE:
            return v >= c;
        case H5VL_STREAM_PRED_EQ:
            return v == c;
        case H5VL_STREAM_PRED_NE:
            return v != c;
        default:
            return 0;
    }
} /* end H5VL__stream_pred_match_d() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_eval_predicate
 *
 * Purpose:     M9: the vs_tr_predicate_fn the writer's push path calls (see
 *              tr_mercury.h). Decide, for a slice of raw_buf about to be
 *              sent to one subscriber, which elements satisfy that
 *              subscriber's predicate, and hand back the maximal contiguous
 *              runs of them.
 *
 *              Both sides of the comparison are moved into one canonical
 *              type with H5Tconvert() rather than compared byte-wise: that
 *              is what makes a big-endian writer, a 16-bit-int subscriber and
 *              a float constant against integer data all behave, and it is
 *              the same "borrow HDF5's own engine" reasoning decision #3
 *              applies to precision. Canonical type is chosen from the
 *              *data's* class -- long long for integers, double for floats --
 *              so the comparison never loses information the data itself
 *              carries.
 *
 *              Declines (-1, meaning "send the whole overlap as if no
 *              predicate existed") rather than guessing whenever it cannot
 *              be sure: a class it does not handle, an unsigned 64-bit type
 *              whose values may exceed LLONG_MAX, a float wider than double,
 *              an element size disagreeing with the decoded type, or any
 *              failed HDF5 call. Under-sending would be data loss; over-
 *              sending is only inefficiency.
 *
 * Return:      Number of runs written (>= 0), or -1 to decline.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_eval_predicate(const void *raw_buf, uint64_t elem_size, uint64_t count,
                            const uint8_t *pred_enc, uint64_t pred_enc_len, const uint8_t *type_enc,
                            uint64_t type_enc_len, vs_tr_run_t *runs, int max_runs, int *coalesced)
{
    hid_t       dtype = H5I_INVALID_HID, ptype = H5I_INVALID_HID, canon = H5I_INVALID_HID;
    H5T_class_t cls;
    size_t      canon_size, type_len, val_len;
    uint8_t    *work = NULL, *cval = NULL;
    unsigned    op;
    uint64_t    i;
    uint64_t    first_match = 0, last_match = 0;
    int         n_runs = 0, any = 0, overflow = 0;
    int         ret_value = -1;

    if (coalesced)
        *coalesced = 0;
    if (!raw_buf || !runs || max_runs <= 0 || count == 0 || elem_size == 0)
        return -1;
    if (!pred_enc || pred_enc_len < H5VL_STREAM_PRED_HDR || !type_enc || type_enc_len == 0)
        return -1;
    if (pred_enc[0] != H5VL_STREAM_PRED_VERSION)
        return -1;

    op       = pred_enc[1];
    type_len = (size_t)H5VL__stream_get_u32le(pred_enc + 4);
    val_len  = (size_t)H5VL__stream_get_u32le(pred_enc + 8);
    if ((uint64_t)H5VL_STREAM_PRED_HDR + type_len + val_len != pred_enc_len)
        return -1;

    /* The data's own type, and the constant's. */
    if ((dtype = H5Tdecode2(type_enc, (size_t)type_enc_len)) < 0)
        goto done;
    if ((ptype = H5Tdecode2(pred_enc + H5VL_STREAM_PRED_HDR, type_len)) < 0)
        goto done;
    if (H5Tget_size(dtype) != (size_t)elem_size)
        goto done;

    cls = H5Tget_class(dtype);
    if (cls == H5T_INTEGER) {
        /* An unsigned 64-bit value can exceed what long long represents, and
         * silently wrapping it would answer the predicate wrongly rather than
         * declining to answer. */
        if (H5Tget_sign(dtype) == H5T_SGN_NONE && H5Tget_size(dtype) >= sizeof(long long))
            goto done;
        canon = H5T_NATIVE_LLONG;
    }
    else if (cls == H5T_FLOAT) {
        if (H5Tget_size(dtype) > sizeof(double))
            goto done;
        canon = H5T_NATIVE_DOUBLE;
    }
    else
        goto done; /* compound, string, reference, ... -- not a value test */

    canon_size = H5Tget_size(canon);

    /* H5Tconvert() works in place and needs room for the wider of the two
     * representations, for the constant and for the data alike. */
    if (NULL == (cval = (uint8_t *)calloc(1, (val_len > canon_size ? val_len : canon_size))))
        goto done;
    memcpy(cval, pred_enc + H5VL_STREAM_PRED_HDR + type_len, val_len);
    if (H5Tconvert(ptype, canon, 1, cval, NULL, H5P_DEFAULT) < 0)
        goto done;

    {
        /* H5Tconvert() converts in place: elements arrive packed at the
         * source size and leave packed at the destination size, so the buffer
         * has to be big enough for the wider of the two. One call for the
         * whole slice -- batching is the reason to use the engine at all. */
        size_t stride = (size_t)elem_size > canon_size ? (size_t)elem_size : canon_size;

        if (NULL == (work = (uint8_t *)malloc((size_t)count * stride)))
            goto done;
        memcpy(work, raw_buf, (size_t)count * (size_t)elem_size);
        if (H5Tconvert(dtype, canon, (size_t)count, work, NULL, H5P_DEFAULT) < 0)
            goto done;
    }

    for (i = 0; i < count; i++) {
        int match;

        if (cls == H5T_INTEGER) {
            long long v, c;

            memcpy(&v, work + (size_t)i * canon_size, sizeof(v));
            memcpy(&c, cval, sizeof(c));
            match = H5VL__stream_pred_match_ll(v, c, op);
        }
        else {
            double v, c;

            memcpy(&v, work + (size_t)i * canon_size, sizeof(v));
            memcpy(&c, cval, sizeof(c));
            match = H5VL__stream_pred_match_d(v, c, op);
        }

        if (!match)
            continue;

        if (!any) {
            first_match = i;
            any          = 1;
        }
        last_match = i;

        if (n_runs > 0 && runs[n_runs - 1].start + runs[n_runs - 1].count == i)
            runs[n_runs - 1].count++;
        else if (n_runs < max_runs) {
            runs[n_runs].start = i;
            runs[n_runs].count = 1;
            n_runs++;
        }
        else
            overflow = 1;
    }

    /* Too fragmented to describe run by run: send the span containing every
     * match instead. A superset, never a truncation -- see vs_tr_predicate_fn
     * and VS_TR_MAX_PRED_RUNS. */
    if (overflow) {
        runs[0].start = first_match;
        runs[0].count = last_match - first_match + 1;
        n_runs        = 1;
        if (coalesced)
            *coalesced = 1;
    }

    /* Nothing else can observe that the writer did this work -- a subscriber
     * sees only what arrives, and "fewer bytes" is indistinguishable from
     * "the writer wrote less" -- so a test needs this to tell the two apart.
     * Same reasoning as VOL_STREAM_DEBUG_REFILTER above. */
    if (H5VL__stream_debug_predicate()) {
        uint64_t matched = 0;
        int      r;

        for (r = 0; r < n_runs; r++)
            matched += runs[r].count;
        fprintf(stderr, "  predicate scanned=%llu matched=%llu runs=%d%s\n", (unsigned long long)count,
                (unsigned long long)matched, n_runs, overflow ? " (coalesced)" : "");
    }

    ret_value = n_runs;

done:
    free(work);
    free(cval);
    if (dtype >= 0)
        H5Tclose(dtype);
    if (ptype >= 0)
        H5Tclose(ptype);
    return ret_value;
} /* end H5VL__stream_eval_predicate() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_selection_runs
 *
 * Purpose:     M8.5 follow-up: the vs_tr_selection_fn the writer's push path
 *              calls (see tr_mercury.h). Report which parts of a flat
 *              element range a subscriber's *selection* actually covers,
 *              rather than serving the whole span its bounds describe.
 *
 *              Routing has always reduced a subscription to
 *              H5Sget_select_bounds()'s span, linearized. For a selection
 *              contiguous in flat order -- a whole object, a leading-
 *              dimension slab, a 1-D subrange -- the span *is* the
 *              selection and nothing here changes. For one that is not, the
 *              span is a strict superset: column 3 of a 6x8 dataset is 6
 *              elements at flat 3, 11, 19, 27, 35, 43, whose span covers 41
 *              of the 48 elements -- and all 41 were being sent.
 *
 *              The selection's own flat runs are exactly what
 *              H5VL__stream_space_flat_runs() already computes for the write
 *              side, so this is that decomposition clipped to the range
 *              being pushed.
 *
 *              Both dataspaces are decoded and their *extents* compared
 *              first. A flat index only means the same thing in two spaces
 *              of the same shape, and getting that wrong is precisely the
 *              bug that produced silent data loss twice here already (N-D
 *              subscriptions truncated to one element, strided writes
 *              pushed at wrong indices). Disagreeing extents decline rather
 *              than guess.
 *
 * Return:      Number of runs written (>= 0), or -1 to decline -- on which
 *              the caller sends the whole range, the behavior this refines.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_selection_runs(const uint8_t *sub_space_enc, uint64_t sub_space_enc_len,
                            const uint8_t *write_space_enc, uint64_t write_space_enc_len,
                            uint64_t range_start, uint64_t range_count, vs_tr_run_t *runs, int max_runs)
{
    hid_t                  sub = H5I_INVALID_HID, wsp = H5I_INVALID_HID;
    H5VL_stream_flat_run_t sel_runs[H5VL_STREAM_MAX_PUSH_RUNS];
    int                    n_sel, i, out = 0;
    int                    ret_value = -1;

    if (!sub_space_enc || sub_space_enc_len == 0 || !runs || max_runs <= 0 || range_count == 0)
        return -1;
    /* sel_runs is the scratch the decomposition writes into, so the caller's
     * budget can never exceed it. The transport's cap (VS_TR_MAX_PRED_RUNS)
     * is the smaller of the two today; clamp rather than assume. */
    if (max_runs > H5VL_STREAM_MAX_PUSH_RUNS)
        max_runs = H5VL_STREAM_MAX_PUSH_RUNS;
    /* Without the write's own space there is nothing to check the
     * subscriber's flat indices against, so decline rather than trust them. */
    if (!write_space_enc || write_space_enc_len == 0)
        return -1;

    if ((sub = H5Sdecode(sub_space_enc)) < 0)
        goto done;
    if ((wsp = H5Sdecode(write_space_enc)) < 0)
        goto done;

    {
        hsize_t sdims[H5S_MAX_RANK], wdims[H5S_MAX_RANK];
        int     srank, wrank, d;

        if ((srank = H5Sget_simple_extent_dims(sub, sdims, NULL)) < 0)
            goto done;
        if ((wrank = H5Sget_simple_extent_dims(wsp, wdims, NULL)) < 0)
            goto done;
        if (srank != wrank)
            goto done;
        /* Extent COMPATIBILITY, not equality. A flat row-major index is
         * i0*stride0 + (the rest), and stride0 is the product of dimensions
         * 1..rank-1 -- so dimension 0 may differ freely between the two
         * spaces without any flat index changing meaning, while a
         * disagreement in any TRAILING dimension changes every stride and
         * makes the indices incomparable.
         *
         * Requiring equality on all dimensions, as this did originally, is
         * safe but useless on a stream: a subscription is made once against
         * the shape the object will end up with, while the object's dim-0
         * extent grows at every step, so the two agreed at no step but the
         * last and this refinement declined for the entire life of every
         * growing dataset -- silently serving the whole bounding span that
         * it exists to avoid. Measured at a 7.9x over-send for an
         * across-track band; see the remote-sensing case study in the RFC
         * and test/t_subvolume_grow.c, which pins it. */
        for (d = 1; d < srank; d++)
            if (sdims[d] != wdims[d])
                goto done;
    }

    /* Decompose only the range actually being pushed. The clipping is done
     * inside the decomposition rather than here so that runs outside the
     * range never consume the run budget -- the difference between a budget
     * that bounds this answer's complexity and one that bounds the whole
     * subscription's. */
    if ((n_sel = H5VL__stream_space_flat_runs_range(sub, range_start, range_start + range_count, sel_runs,
                                                     max_runs)) < 0)
        goto done; /* too fragmented to describe -- decline, never truncate */

    for (i = 0; i < n_sel; i++) {
        /* Report offsets relative to the range, which is what the caller
         * slices its payload with. */
        runs[out].start = sel_runs[i].start - range_start;
        runs[out].count = sel_runs[i].count;
        out++;
    }

    ret_value = out;

done:
    if (sub >= 0)
        H5Sclose(sub);
    if (wsp >= 0)
        H5Sclose(wsp);
    return ret_value;
} /* end H5VL__stream_selection_runs() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_unfilter_pushed_data
 *
 * Purpose:     M8.5 precision: the reverse of H5VL__stream_refilter_for_
 *              subscriber() -- given the filtered bytes a push carried plus
 *              the dcpl_enc/type_enc/filter_mask it arrived with, reconstruct
 *              the decoded values a caller of H5Fget_subscribed_data()
 *              actually wants. Builds the identical single-whole-extent-
 *              chunk in-memory dataset the writer side built, injects the
 *              already-filtered bytes directly into chunk storage via
 *              H5Dwrite_chunk() (bypassing the pipeline on the way in, since
 *              they are already filtered), then reads it back normally
 *              (H5Dread(), which decodes: unfilters via that same pipeline)
 *              to get the real values.
 *
 * Return:      0 on success, with *out_buf (malloc'd, caller frees) and
 *              *out_len filled in; -1 on failure (caller falls back to
 *              handing back the raw filtered bytes -- degraded, not fatal).
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_unfilter_pushed_data(const void *filtered_buf, uint64_t filtered_len, const uint8_t *dcpl_enc,
                                    uint64_t dcpl_enc_len, const uint8_t *type_enc, uint64_t type_enc_len,
                                    uint64_t count, uint32_t filter_mask, void **out_buf, size_t *out_len)
{
    hid_t   dcpl = -1, type = -1, space = -1, fapl = -1, fid = -1, ds = -1;
    hsize_t dims[1];
    hsize_t chunk_offset[1] = {0};
    void   *decoded = NULL;
    size_t  elem_size;
    char    scratch[64];
    int     ret_value = -1;

    if (count == 0 || !dcpl_enc || dcpl_enc_len == 0 || !type_enc || type_enc_len == 0)
        return -1;

    if ((dcpl = H5Pdecode(dcpl_enc)) < 0)
        goto done;
    if ((type = H5Tdecode2(type_enc, (size_t)type_enc_len)) < 0)
        goto done;
    if ((elem_size = H5Tget_size(type)) == 0)
        goto done;

    dims[0] = (hsize_t)count;
    if ((space = H5Screate_simple(1, dims, NULL)) < 0)
        goto done;
    if (H5Pset_chunk(dcpl, 1, dims) < 0)
        goto done;

    if ((fapl = H5VL__stream_scratch_fapl()) < 0)
        goto done;
    H5VL__stream_scratch_name("unfilter", scratch, sizeof(scratch));
    if ((fid = H5Fcreate(scratch, H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) < 0)
        goto done;
    if ((ds = H5Dcreate2(fid, "d", type, space, H5P_DEFAULT, dcpl, H5P_DEFAULT)) < 0)
        goto done;

    if (H5Dwrite_chunk(ds, H5P_DEFAULT, filter_mask, chunk_offset, (size_t)filtered_len, filtered_buf) < 0)
        goto done;

    if (NULL == (decoded = malloc(elem_size * (size_t)count)))
        goto done;
    if (H5Dread(ds, type, H5S_ALL, H5S_ALL, H5P_DEFAULT, decoded) < 0)
        goto done;

    *out_buf  = decoded;
    *out_len  = elem_size * (size_t)count;
    decoded   = NULL;
    ret_value = 0;

done:
    free(decoded);
    if (ds >= 0)
        H5Dclose(ds);
    if (fid >= 0)
        H5Fclose(fid);
    if (fapl >= 0)
        H5Pclose(fapl);
    if (space >= 0)
        H5Sclose(space);
    if (type >= 0)
        H5Tclose(type);
    if (dcpl >= 0)
        H5Pclose(dcpl);
    return ret_value;
} /* end H5VL__stream_unfilter_pushed_data() */

/*-------------------------------------------------------------------------
 * M10: the live schema -- what a running writer says its stream contains.
 *
 * The wire format is this project's own, hand-rolled and explicitly
 * little-endian, for the reason the VL length tag taught (see the
 * cross-endian section in docs/dev-plan.md): the contents are HDF5's own
 * portable H5Tencode()/H5Sencode2() bytes, but the framing around them is
 * ours and has to be readable by a subscriber of the other endianness.
 *
 *   header, 16 bytes
 *     u8  version                 u8  reserved (0)
 *     u16 reserved (0)            u32 n_entries
 *     u64 physical_step           -- the step whose commit published this
 *
 *   then n_entries x (16-byte entry header, then its three variable parts)
 *     u32 path_len (no NUL)       u32 type_enc_len
 *     u32 space_enc_len           u8  kind (vs_Kind_enum_t)
 *     u8  reserved[3]
 *     path bytes, type bytes, space bytes
 *
 * Not a flatbuffer, unlike the step manifest, and deliberately: the manifest
 * is persisted into the file and has to stay readable by a later, different
 * version of this code, which is what flatcc's compatible-evolution rules
 * buy. A schema blob lives for exactly one RPC between two processes that
 * are talking right now, so the version byte is enough, and keeping flatcc
 * out of the transport path leaves tr_mercury.c free of it too.
 *-------------------------------------------------------------------------
 */
#define H5VL_STREAM_SCHEMA_VERSION 1
#define H5VL_STREAM_SCHEMA_HDR     16
#define H5VL_STREAM_SCHEMA_ENT_HDR 16

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_schema_upsert
 *
 * Purpose:     Fold one of a committing step's pending entries into the
 *              file's published schema, marking it dirty only if this entry
 *              actually changed something.
 *
 *              The comparison is H5Tequal()/H5Sextent_equal() against the
 *              ids kept from last time rather than a memcmp of freshly
 *              encoded bytes, so the ordinary case -- the same objects
 *              rewritten at the same shape, step after step -- costs two
 *              cheap library calls per entry and no encoding at all. Only a
 *              real change (a path first seen, a datatype changed, an extent
 *              resized) pays for H5Tencode()/H5Sencode2().
 *
 * Return:      Success:    0
 *              Failure:    -1, schema left as it was
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_schema_upsert(H5VL_stream_file_state_t *fs, const H5VL_stream_pending_entry_t *pe)
{
    H5VL_stream_schema_entry_t *e          = NULL;
    hid_t                        extent     = H5I_INVALID_HID;
    uint8_t                     *type_enc   = NULL;
    uint8_t                     *space_enc  = NULL;
    size_t                       type_len   = 0;
    size_t                       space_len  = 0;
    size_t                       idx;
    int                          found;

    if (!pe->path || pe->type_id < 0 || pe->space_id < 0)
        return 0; /* nothing describable -- not an error, just not schema */

    found = (0 == H5VL__stream_pathmap_find(&fs->schema_map, pe->path, &idx));
    if (found) {
        e = &fs->schema[idx];
        if (e->kind == pe->kind && H5Tequal(e->type_id, pe->type_id) > 0 &&
            H5Sextent_equal(e->space_id, pe->space_id) > 0)
            return 0; /* unchanged -- the steady-state path, and the point */
    }

    /* The extent, with the selection dropped: a selection describes one
     * write, and a consumer reading a schema wants the object's shape so it
     * can build a selection of its own. */
    if ((extent = H5Scopy(pe->space_id)) < 0)
        return -1;
    if (H5Sget_simple_extent_type(extent) == H5S_SIMPLE && H5Sselect_all(extent) < 0)
        goto error;

    if (H5VL__stream_encode_type(pe->type_id, &type_enc, &type_len) < 0)
        goto error;
    if (H5VL__stream_encode_space(extent, &space_enc, &space_len) < 0)
        goto error;

    if (found) {
        H5Tclose(e->type_id);
        H5Sclose(e->space_id);
        free(e->type_enc);
        free(e->space_enc);
    }
    else {
        if (fs->n_schema == fs->cap_schema) {
            size_t                       new_cap = fs->cap_schema ? fs->cap_schema * 2 : 8;
            H5VL_stream_schema_entry_t *grown;

            if (NULL == (grown = (H5VL_stream_schema_entry_t *)realloc(fs->schema,
                                                                        new_cap * sizeof(*fs->schema))))
                goto error;
            fs->schema     = grown;
            fs->cap_schema = new_cap;
        }
        e = &fs->schema[fs->n_schema];
        memset(e, 0, sizeof(*e));
        if (NULL == (e->path = strdup(pe->path)))
            goto error;
        if (H5VL__stream_pathmap_set(&fs->schema_map, pe->path, fs->n_schema) < 0) {
            free(e->path);
            goto error;
        }
        fs->n_schema++;
    }

    e->kind           = pe->kind;
    e->type_id        = H5Tcopy(pe->type_id);
    e->space_id       = extent;
    e->type_enc       = type_enc;
    e->type_enc_len   = type_len;
    e->space_enc      = space_enc;
    e->space_enc_len  = space_len;
    fs->schema_dirty  = 1;

    return 0;

error:
    if (extent >= 0)
        H5Sclose(extent);
    free(type_enc);
    free(space_enc);
    return -1;
} /* end H5VL__stream_schema_upsert() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_encode_schema
 *
 * Purpose:     Pack the whole published schema into the blob above. Caller
 *              frees *buf.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_encode_schema(H5VL_stream_file_state_t *fs, uint64_t physical_step, uint8_t **buf, size_t *len)
{
    size_t   total = H5VL_STREAM_SCHEMA_HDR;
    size_t   i, off;
    uint8_t *out;

    for (i = 0; i < fs->n_schema; i++)
        total += H5VL_STREAM_SCHEMA_ENT_HDR + strlen(fs->schema[i].path) + fs->schema[i].type_enc_len +
                 fs->schema[i].space_enc_len;

    if (NULL == (out = (uint8_t *)malloc(total)))
        return -1;

    out[0] = (uint8_t)H5VL_STREAM_SCHEMA_VERSION;
    out[1] = 0;
    H5VL__stream_put_u16le(out + 2, 0);
    H5VL__stream_put_u32le(out + 4, (uint32_t)fs->n_schema);
    H5VL__stream_put_u64le(out + 8, physical_step);

    off = H5VL_STREAM_SCHEMA_HDR;
    for (i = 0; i < fs->n_schema; i++) {
        H5VL_stream_schema_entry_t *e        = &fs->schema[i];
        size_t                       path_len = strlen(e->path);

        H5VL__stream_put_u32le(out + off, (uint32_t)path_len);
        H5VL__stream_put_u32le(out + off + 4, (uint32_t)e->type_enc_len);
        H5VL__stream_put_u32le(out + off + 8, (uint32_t)e->space_enc_len);
        out[off + 12] = (uint8_t)e->kind;
        out[off + 13] = 0;
        out[off + 14] = 0;
        out[off + 15] = 0;
        off += H5VL_STREAM_SCHEMA_ENT_HDR;

        memcpy(out + off, e->path, path_len);
        off += path_len;
        memcpy(out + off, e->type_enc, e->type_enc_len);
        off += e->type_enc_len;
        memcpy(out + off, e->space_enc, e->space_enc_len);
        off += e->space_enc_len;
    }

    *buf = out;
    *len = total;
    return 0;
} /* end H5VL__stream_encode_schema() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_publish_schema
 *
 * Purpose:     Called from H5Fend_step() with the committing step's entries
 *              still in the pending buffer: fold them into the schema and,
 *              if that changed anything, hand the transport a fresh blob to
 *              answer live queries with.
 *
 *              Best-effort, like every other transport call end_step()
 *              makes. A schema that fails to encode costs a reader its
 *              variable list, which is worth reporting nowhere and failing
 *              nothing: the step itself is already durable, and the next
 *              step republishes.
 *
 * Return:      void
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_publish_schema(H5VL_stream_file_state_t *fs, uint64_t physical_step)
{
    uint8_t *blob = NULL;
    size_t   len  = 0;
    size_t   i;

    if (!fs->transport)
        return;

    for (i = 0; i < fs->n_pending; i++)
        H5VL__stream_schema_upsert(fs, &fs->pending[i]);

    if (!fs->schema_dirty)
        return;

    if (H5VL__stream_encode_schema(fs, physical_step, &blob, &len) < 0)
        return;

    vs_tr_writer_publish_schema(fs->transport, physical_step, blob, (uint64_t)len);
    free(blob);
    fs->schema_dirty = 0;
} /* end H5VL__stream_publish_schema() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_decode_schema
 *
 * Purpose:     Reader side: turn a received blob back into real ids.
 *
 *              Every length is bounds-checked against what actually arrived
 *              rather than trusted. This is the only place in the connector
 *              where a buffer from another process is walked structurally,
 *              and a truncated or hostile blob must fail the call, not index
 *              past the end of it.
 *
 *              The framing is fully checked; the payloads are as checked as
 *              HDF5 allows. H5Tdecode2() takes the length and is given it;
 *              H5Sdecode() takes none, so for the dataspace this can only
 *              guarantee that its *declared* extent lies inside what arrived.
 *              That is the same exposure the manifest replay path has had
 *              since M2, and it is HDF5's API surface rather than this
 *              protocol's framing.
 *
 * Return:      Success:    0, *out_vars newly allocated (H5Ffree_stream_
 *                          schema() releases it)
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_decode_schema(const uint8_t *blob, size_t len, size_t *out_n, H5F_stream_var_t **out_vars)
{
    H5F_stream_var_t *vars = NULL;
    uint32_t           n, i;
    size_t             off;

    if (!blob || len < H5VL_STREAM_SCHEMA_HDR)
        return -1;
    if (blob[0] != H5VL_STREAM_SCHEMA_VERSION)
        return -1;

    n = H5VL__stream_get_u32le(blob + 4);
    if (n == 0) {
        *out_n    = 0;
        *out_vars = NULL;
        return 0;
    }
    if (NULL == (vars = (H5F_stream_var_t *)calloc(n, sizeof(*vars))))
        return -1;
    for (i = 0; i < n; i++) {
        vars[i].type_id  = H5I_INVALID_HID;
        vars[i].space_id = H5I_INVALID_HID;
    }

    off = H5VL_STREAM_SCHEMA_HDR;
    for (i = 0; i < n; i++) {
        uint32_t path_len, type_len, space_len;

        if (off + H5VL_STREAM_SCHEMA_ENT_HDR > len)
            goto error;
        path_len  = H5VL__stream_get_u32le(blob + off);
        type_len  = H5VL__stream_get_u32le(blob + off + 4);
        space_len = H5VL__stream_get_u32le(blob + off + 8);
        vars[i].is_attr = (blob[off + 12] == (uint8_t)vs_Kind_Attr) ? 1u : 0u;
        off += H5VL_STREAM_SCHEMA_ENT_HDR;

        /* Added rather than summed into a single comparison so an overflowing
         * length cannot wrap past the check. */
        if (path_len > len - off)
            goto error;
        if (NULL == (vars[i].path = (char *)malloc((size_t)path_len + 1)))
            goto error;
        memcpy(vars[i].path, blob + off, path_len);
        vars[i].path[path_len] = '\0';
        off += path_len;

        if (type_len > len - off)
            goto error;
        if ((vars[i].type_id = H5Tdecode2(blob + off, (size_t)type_len)) < 0)
            goto error;
        off += type_len;

        if (space_len > len - off)
            goto error;
        if ((vars[i].space_id = H5Sdecode(blob + off)) < 0)
            goto error;
        off += space_len;
    }

    *out_n    = (size_t)n;
    *out_vars = vars;
    return 0;

error:
    H5Ffree_stream_schema((size_t)n, vars);
    return -1;
} /* end H5VL__stream_decode_schema() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_schema_clear
 *
 * Purpose:     Release the published schema at file close.
 *
 * Return:      void
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_schema_clear(H5VL_stream_file_state_t *fs)
{
    size_t i;

    for (i = 0; i < fs->n_schema; i++) {
        free(fs->schema[i].path);
        free(fs->schema[i].type_enc);
        free(fs->schema[i].space_enc);
        if (fs->schema[i].type_id > 0)
            H5Tclose(fs->schema[i].type_id);
        if (fs->schema[i].space_id > 0)
            H5Sclose(fs->schema[i].space_id);
    }
    free(fs->schema);
    fs->schema     = NULL;
    fs->n_schema   = 0;
    fs->cap_schema = 0;
    H5VL__stream_pathmap_clear(&fs->schema_map);
} /* end H5VL__stream_schema_clear() */
#endif /* VOL_STREAM_HAVE_MERCURY */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_type_cache_lookup / H5VL__stream_type_cache_upsert
 *
 * Purpose:     dev-plan.md's residual risks: a DsetWrite entry's type_enc
 *              was unconditionally re-H5Tencode()'d and re-persisted to
 *              /step/<n>/.manifest on every single write, even though a
 *              dataset's type never changes after creation -- real,
 *              unbounded metadata bloat at high step cadence. These two
 *              helpers back a small per-path cache (one array on the
 *              writer side, a mirror on the replay side, both hung off
 *              file_state) that lets H5VL__stream_build_manifest() omit a
 *              DsetWrite entry's type_enc entirely when it is byte-identical
 *              to the last one sent for that path, and lets
 *              H5VL__stream_replay_manifest() resolve that omission back
 *              into real bytes. No schema change was needed: an omitted
 *              flatbuffers vector field decodes as NULL with
 *              flatbuffers_uint8_vec_len() == 0 (verified against flatcc's
 *              own __flatbuffers_vec_len() macro), a sentinel no valid
 *              H5Tencode() output can ever produce, so this is unambiguous
 *              and fully backward compatible with a manifest that predates
 *              caching (every entry there has real bytes, so the cache
 *              simply never triggers for it).
 *
 * Return:      lookup:  the cached entry's type_enc/len (may be a 0-length
 *                        result if truly not found -- callers distinguish
 *                        via the returned pointer being NULL)
 *              upsert:  0 on success, -1 on failure (out of memory)
 *-------------------------------------------------------------------------
 */
static const uint8_t *
H5VL__stream_type_cache_lookup(H5VL_stream_type_cache_entry_t *arr, H5VL_stream_pathmap_t *map,
                                const char *path, size_t *out_len)
{
    size_t i;

    if (0 != H5VL__stream_pathmap_find(map, path, &i))
        return NULL;

    *out_len = arr[i].type_enc_len;
    return arr[i].type_enc;
} /* end H5VL__stream_type_cache_lookup() */

static herr_t
H5VL__stream_type_cache_upsert(H5VL_stream_type_cache_entry_t **arr, size_t *n, size_t *cap,
                                H5VL_stream_pathmap_t *map, const char *path, const uint8_t *type_enc,
                                size_t type_enc_len)
{
    size_t i;
    uint8_t *copy;

    if (NULL == (copy = (uint8_t *)malloc(type_enc_len ? type_enc_len : 1)))
        return -1;
    if (type_enc_len > 0)
        memcpy(copy, type_enc, type_enc_len);

    if (0 == H5VL__stream_pathmap_find(map, path, &i)) {
        free((*arr)[i].type_enc);
        (*arr)[i].type_enc     = copy;
        (*arr)[i].type_enc_len = type_enc_len;
        return 0;
    }

    if (*n == *cap) {
        size_t                            new_cap = *cap ? *cap * 2 : 8;
        H5VL_stream_type_cache_entry_t *grown;

        if (NULL == (grown = (H5VL_stream_type_cache_entry_t *)realloc(*arr, new_cap * sizeof(**arr)))) {
            free(copy);
            return -1;
        }
        *arr = grown;
        *cap = new_cap;
    }

    if (NULL == ((*arr)[*n].path = strdup(path))) {
        free(copy);
        return -1;
    }
    (*arr)[*n].type_enc     = copy;
    (*arr)[*n].type_enc_len = type_enc_len;
    if (H5VL__stream_pathmap_set(map, path, *n) < 0)
        return -1;
    (*n)++;
    return 0;
} /* end H5VL__stream_type_cache_upsert() */

static void
H5VL__stream_type_cache_clear(H5VL_stream_type_cache_entry_t *arr, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        free(arr[i].path);
        free(arr[i].type_enc);
    }
    free(arr);
} /* end H5VL__stream_type_cache_clear() */

/*-------------------------------------------------------------------------
 * H5VL_stream_pathmap_t -- see its typedef's comment.
 *
 * FNV-1a over the path bytes. Chosen for being short enough to read at a
 * glance and well-behaved on the strings actually used as keys here (HDF5
 * object paths, which share long common prefixes -- "/mesh/block00/rho",
 * "/mesh/block01/rho" -- and so punish hashes that fold weakly on the tail).
 *-------------------------------------------------------------------------
 */
static size_t
H5VL__stream_pathmap_hash(const char *s)
{
    size_t h = (size_t)1469598103934665603ULL; /* FNV offset basis */

    while (*s) {
        h ^= (size_t)(unsigned char)*s++;
        h *= (size_t)1099511628211ULL; /* FNV prime */
    }
    return h;
}

/* Returns the slot holding key, or the empty slot where it belongs. Requires
 * cap > 0 and at least one empty slot, both of which the grow policy keeps
 * true. */
static size_t
H5VL__stream_pathmap_slot(const H5VL_stream_pathmap_t *m, const char *key)
{
    size_t mask = m->cap - 1;
    size_t i    = H5VL__stream_pathmap_hash(key) & mask;

    while (m->keys[i] && strcmp(m->keys[i], key) != 0)
        i = (i + 1) & mask;

    return i;
}

static herr_t
H5VL__stream_pathmap_grow(H5VL_stream_pathmap_t *m)
{
    H5VL_stream_pathmap_t bigger;
    size_t                i;

    memset(&bigger, 0, sizeof(bigger));
    bigger.cap = m->cap ? m->cap * 2 : 16;

    if (NULL == (bigger.keys = (char **)calloc(bigger.cap, sizeof(char *))))
        return -1;
    if (NULL == (bigger.vals = (size_t *)calloc(bigger.cap, sizeof(size_t)))) {
        free(bigger.keys);
        return -1;
    }

    /* Rehash by moving the key pointers, not copying the strings. */
    for (i = 0; i < m->cap; i++)
        if (m->keys[i]) {
            size_t j = H5VL__stream_pathmap_slot(&bigger, m->keys[i]);

            bigger.keys[j] = m->keys[i];
            bigger.vals[j] = m->vals[i];
            bigger.n++;
        }

    free(m->keys);
    free(m->vals);
    *m = bigger;
    return 0;
}

/* 0 and *out_index set if key is present, -1 if not. */
static herr_t
H5VL__stream_pathmap_find(const H5VL_stream_pathmap_t *m, const char *key, size_t *out_index)
{
    size_t i;

    if (m->cap == 0)
        return -1;

    i = H5VL__stream_pathmap_slot(m, key);
    if (!m->keys[i])
        return -1;

    *out_index = m->vals[i];
    return 0;
}

/* Insert or overwrite. Copies key. */
static herr_t
H5VL__stream_pathmap_set(H5VL_stream_pathmap_t *m, const char *key, size_t index)
{
    size_t i;

    if (m->cap == 0 || (m->n + 1) * 10 >= m->cap * 7) /* keep load under 70% */
        if (H5VL__stream_pathmap_grow(m) < 0)
            return -1;

    i = H5VL__stream_pathmap_slot(m, key);
    if (!m->keys[i]) {
        if (NULL == (m->keys[i] = strdup(key)))
            return -1;
        m->n++;
    }
    m->vals[i] = index;
    return 0;
}

static void
H5VL__stream_pathmap_clear(H5VL_stream_pathmap_t *m)
{
    size_t i;

    for (i = 0; i < m->cap; i++)
        free(m->keys[i]);
    free(m->keys);
    free(m->vals);
    memset(m, 0, sizeof(*m));
}

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_stage_payload
 *
 * Purpose:     Whether to persist each step's "/step/<n>/.payload" staging
 *              dataset. Default on, matching every release so far; set
 *              VOL_STREAM_STAGE_PAYLOAD=0 to leave it out.
 *
 *              It is worth knowing what it costs before choosing. .payload
 *              holds the step's raw bytes, and the real objects replayed
 *              beside it hold the same data, so a stream file is a little
 *              over twice the size of the data in it: measured at 8.22 MB for
 *              a 4.00 MB write, with .payload accounting for 4.22 MB of that.
 *              Deflating it (see the DCPL below) recovers most of the
 *              duplication for compressible data and none of it otherwise,
 *              which is why the multiplier survives on the incompressible
 *              case that measurement used.
 *
 *              Nothing in this connector reads it back. The reader index
 *              decodes only .manifest (H5VL__stream_reader_index_one_step()),
 *              spilled steps come from BAKE rather than the file, and
 *              h5stream skips any "."-prefixed name as bookkeeping. It exists
 *              for inspectability and for a future transport that could reuse
 *              staged bytes -- both real, neither free.
 *
 *              **File size is not the dominant cost -- CPU time is, and by a
 *              lot.** Measured on benchmark/adios2_compare/'s growing-array
 *              workload (test/b_stream_grow.c, a step rewriting the whole
 *              current array every time, up to 1.6 MiB at the final step):
 *              turning this OFF took writer-side commit latency from a mean
 *              of ~5.7-7.3ms down to ~0.87-0.89ms (roughly 6-8x) and
 *              aggregate throughput from ~140-145 MiB/s up to ~865-880 MiB/s
 *              (roughly 6x) -- closing most of the gap this project's own
 *              ADIOS2 SST comparison measured (docs/dev-plan.md). `perf
 *              record` on the writer isolates why: with staging on, the
 *              single largest cost by far is zlib `deflate()` (called via
 *              H5Z__filter_deflate() from H5D__chunk_flush_entry()), because
 *              the DCPL below always chunks .payload as ONE chunk spanning
 *              the whole (in this workload, growing) buffer -- deflating an
 *              ever-larger payload from scratch every single step, even at
 *              the already-fastest level (1) this DCPL requests. With
 *              staging off, that cost disappears entirely from the profile;
 *              what remains (Mercury's own RPC byte-copying, ordinary HDF5
 *              metadata operations for the real replayed object) is the
 *              much harder floor to lower further.
 *
 *              Left ON by default deliberately: it is long-standing,
 *              documented, and asserted by test/t_payload_compress.c, so
 *              flipping the default silently is not this knob's job. Deciding
 *              that 2x file size (or, for a workload like the one measured
 *              above, a 6-8x latency/throughput cost) is the wrong trade for
 *              a given deployment is the caller's call, and this is the
 *              lever for it -- a streaming/throughput-sensitive deployment
 *              should measure its own workload against turning this off
 *              before assuming the default is the right choice.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_stage_payload(const H5VL_stream_file_state_t *fs)
{
    /* Deliberately not cached in a static, unlike the two DEBUG flags: those
     * are read inside the per-subscriber, per-run push loop, while this is
     * read once per H5Fend_step(). A cached value is also inherited across
     * fork() already resolved, which silently ignores a setenv() in the
     * child -- exactly how the test for this knob first failed. */
    const char *s = getenv("VOL_STREAM_STAGE_PAYLOAD");

    if (s)
        return !(s[0] == '0' || s[0] == 'n' || s[0] == 'N' || s[0] == 'f' || s[0] == 'F');
    return !(fs && fs->cfg_stage_payload == 0);
} /* end H5VL__stream_stage_payload() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_replay_ensure_group
 *
 * Purpose:     Open the group at abs_path under the file, creating it (and
 *              any missing ancestors) if it does not exist yet. Used to land
 *              a dataset's parent and an attribute's parent group that was
 *              not itself created by a DsetCreate entry replayed earlier in
 *              the same pass.
 *
 *              Walks one path component at a time rather than creating the
 *              whole path in a single H5VLgroup_create() call with
 *              H5Pset_create_intermediate_group() set: that property is read
 *              from HDF5's internal API-context state (H5CX), which only the
 *              *public* H5Gcreate2()/H5Dcreate2() wrappers populate from an
 *              LCPL before dispatching -- calling the H5VL*-level create
 *              functions directly, as replay does throughout, bypasses that
 *              plumbing entirely and the property is silently not honored.
 *              A single-level create against an already-resolved parent has
 *              no such dependency, so walking sidesteps the problem rather
 *              than working around it.
 *
 * Return:      Success:    Underlying group object (caller closes it)
 *              Failure:    NULL
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_replay_ensure_group(void *file_under, hid_t under_vol_id, const char *abs_path)
{
    H5VL_loc_params_t loc_params;
    void              *cur;
    int                cur_is_file;
    const char        *p = abs_path;

    memset(&loc_params, 0, sizeof(loc_params));
    loc_params.type = H5VL_OBJECT_BY_SELF;

    cur         = file_under;
    cur_is_file = 1;

    while (*p == '/')
        p++;

    while (*p) {
        const char *slash    = strchr(p, '/');
        size_t      seg_len  = slash ? (size_t)(slash - p) : strlen(p);
        char        seg[256];
        void       *next;
        hid_t       err_id;

        if (seg_len == 0 || seg_len >= sizeof(seg)) {
            /* HDF5 imposes no such limit of its own, so a legitimate path can
             * reach this. Say which path and how long, rather than failing the
             * whole replay with no indication of what was rejected. */
            char msg[192];

            snprintf(msg, sizeof(msg),
                     "path component of %llu bytes in \"%s\" is empty or exceeds this connector's "
                     "%llu-byte limit for a single name",
                     (unsigned long long)seg_len, abs_path, (unsigned long long)(sizeof(seg) - 1));
            H5VL_STREAM_ERR(H5VL_stream_err_manifest_g, msg);

            if (!cur_is_file)
                H5VLgroup_close(cur, under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            return NULL;
        }
        memcpy(seg, p, seg_len);
        seg[seg_len] = '\0';

        loc_params.obj_type = cur_is_file ? H5I_FILE : H5I_GROUP;

        /* A missing group is the common case -- most of /step/<n>/ is fresh
         * every step -- so probe quietly: swap in a scratch error stack
         * (discarded on restore, so the caller's own stack sees no residue)
         * and disable auto-print for the duration (the stack swap alone
         * only stops the error from lingering -- HDF5's error macros print
         * each frame synchronously as it is pushed, regardless of which
         * stack it lands on). */
        {
            H5E_auto2_t old_func;
            void       *old_data;

            H5Eget_auto2(H5E_DEFAULT, &old_func, &old_data);
            H5Eset_auto2(H5E_DEFAULT, NULL, NULL);
            err_id = H5Eget_current_stack();
            next   = H5VLgroup_open(cur, &loc_params, under_vol_id, seg, H5P_GROUP_ACCESS_DEFAULT,
                                    H5P_DATASET_XFER_DEFAULT, NULL);
            H5Eset_current_stack(err_id);
            H5Eset_auto2(H5E_DEFAULT, old_func, old_data);
        }

        if (!next)
            next = H5VLgroup_create(cur, &loc_params, under_vol_id, seg, H5P_LINK_CREATE_DEFAULT,
                                    H5P_GROUP_CREATE_DEFAULT, H5P_GROUP_ACCESS_DEFAULT,
                                    H5P_DATASET_XFER_DEFAULT, NULL);

        if (!cur_is_file)
            H5VLgroup_close(cur, under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);

        if (!next)
            return NULL;

        cur         = next;
        cur_is_file = 0;

        p = slash ? slash + 1 : p + seg_len;
    }

    return cur_is_file ? NULL : cur; /* abs_path had no components -- nothing to return */
} /* end H5VL__stream_replay_ensure_group() */

/*-------------------------------------------------------------------------
 * M3 reader helpers.
 *
 * A reader's index (physical_step -> logical_ids[], path -> steps carrying
 * it, logical_id -> its authoritative/latest physical_step) is built once,
 * lazily, on the first reader begin_step -- see H5VL__stream_reader_advance().
 * The set of steps is static for the whole reader session (M3 has no live
 * transport yet), so there is nothing to invalidate afterward.
 *-------------------------------------------------------------------------
 */

/* H5L_iterate2_t callback for iterating "/step"'s children: collect every
 * name that parses as a whole base-10 uint64_t -- every step group name
 * H5VL__stream_replay_step() ever creates. Anything else (a hand-added
 * child, say) is skipped, not fatal. */
typedef struct H5VL_stream_step_collector_t {
    uint64_t *steps;
    size_t    n, cap;
    int       failed;
} H5VL_stream_step_collector_t;

static herr_t
H5VL__stream_reader_step_iter_cb(hid_t grp, const char *name, const H5L_info2_t *info, void *op_data)
{
    H5VL_stream_step_collector_t *c = (H5VL_stream_step_collector_t *)op_data;
    char                         *end;
    uint64_t                      v;

    (void)grp;
    (void)info;

    v = strtoull(name, &end, 10);
    if (end == name || *end != '\0')
        return 0; /* not one of ours */

    if (c->n == c->cap) {
        size_t    new_cap = c->cap ? c->cap * 2 : 16;
        uint64_t *grown   = (uint64_t *)realloc(c->steps, new_cap * sizeof(uint64_t));

        if (!grown) {
            c->failed = 1;
            return -1;
        }
        c->steps = grown;
        c->cap   = new_cap;
    }
    c->steps[c->n++] = v;

    return 0;
} /* end H5VL__stream_reader_step_iter_cb() */

static int
H5VL__stream_uint64_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

    return (x > y) - (x < y);
} /* end H5VL__stream_uint64_cmp() */

static int
H5VL__stream_logical_map_cmp(const void *a, const void *b)
{
    const H5VL_stream_logical_map_entry_t *x = (const H5VL_stream_logical_map_entry_t *)a;
    const H5VL_stream_logical_map_entry_t *y = (const H5VL_stream_logical_map_entry_t *)b;

    return (x->logical_id > y->logical_id) - (x->logical_id < y->logical_id);
} /* end H5VL__stream_logical_map_cmp() */

/* logical_id -> largest physical_step seen for it. Callers scan p ascending,
 * so the final value after all steps are folded in is always the
 * authoritative one -- a later restart write supersedes an earlier one, per
 * dev-plan.md decision #1. */
static herr_t
H5VL__stream_logical_map_set(H5VL_stream_file_state_t *fs, uint64_t logical_id, uint64_t physical_step)
{
    size_t i;

    for (i = 0; i < fs->n_logical_map; i++)
        if (fs->logical_map[i].logical_id == logical_id) {
            fs->logical_map[i].physical_step = physical_step;
            return 0;
        }

    if (fs->n_logical_map == fs->cap_logical_map) {
        size_t                            new_cap = fs->cap_logical_map ? fs->cap_logical_map * 2 : 16;
        H5VL_stream_logical_map_entry_t *grown =
            (H5VL_stream_logical_map_entry_t *)realloc(fs->logical_map, new_cap * sizeof(*grown));

        if (!grown)
            return -1;
        fs->logical_map     = grown;
        fs->cap_logical_map = new_cap;
    }

    fs->logical_map[fs->n_logical_map].logical_id    = logical_id;
    fs->logical_map[fs->n_logical_map].physical_step = physical_step;
    fs->n_logical_map++;

    return 0;
} /* end H5VL__stream_logical_map_set() */

/* Append physical_step to path's step list, creating the path's entry in
 * fs->path_index if this is the first time it's seen. Callers scan p
 * ascending, so the per-path step list ends up sorted with no extra work. */
static herr_t
H5VL__stream_path_index_add(H5VL_stream_file_state_t *fs, const char *path, uint64_t physical_step)
{
    size_t                     idx;
    H5VL_stream_path_steps_t *e = NULL;

    if (0 == H5VL__stream_pathmap_find(&fs->path_index_map, path, &idx))
        e = &fs->path_index[idx];

    if (!e) {
        if (fs->n_path_index == fs->cap_path_index) {
            size_t                     new_cap = fs->cap_path_index ? fs->cap_path_index * 2 : 16;
            H5VL_stream_path_steps_t *grown =
                (H5VL_stream_path_steps_t *)realloc(fs->path_index, new_cap * sizeof(*grown));

            if (!grown)
                return -1;
            fs->path_index     = grown;
            fs->cap_path_index = new_cap;
        }
        idx = fs->n_path_index++;
        e   = &fs->path_index[idx];
        memset(e, 0, sizeof(*e));
        if (NULL == (e->path = strdup(path)))
            return -1;
        if (H5VL__stream_pathmap_set(&fs->path_index_map, path, idx) < 0)
            return -1;
    }

    if (e->n_steps == e->cap_steps) {
        size_t    new_cap = e->cap_steps ? e->cap_steps * 2 : 4;
        uint64_t *grown   = (uint64_t *)realloc(e->steps, new_cap * sizeof(uint64_t));

        if (!grown)
            return -1;
        e->steps     = grown;
        e->cap_steps = new_cap;
    }
    e->steps[e->n_steps++] = physical_step;

    return 0;
} /* end H5VL__stream_path_index_add() */

/* Mark path, already in the path index, as a link's. */
static void
H5VL__stream_path_index_mark_link(H5VL_stream_file_state_t *fs, const char *path)
{
    size_t idx;

    if (0 == H5VL__stream_pathmap_find(&fs->path_index_map, path, &idx))
        fs->path_index[idx].is_link = 1;
} /* end H5VL__stream_path_index_mark_link() */

/* Forget step n in the path index: a replay that failed had added it for
 * the objects it got as far as replaying, and the step it describes is being
 * removed. Step n is the newest any path can carry, so it is always last. */
static void
H5VL__stream_path_index_drop_step(H5VL_stream_file_state_t *fs, uint64_t n)
{
    size_t i;

    for (i = 0; i < fs->n_path_index; i++) {
        H5VL_stream_path_steps_t *e = &fs->path_index[i];

        while (e->n_steps > 0 && e->steps[e->n_steps - 1] == n)
            e->n_steps--;
    }
} /* end H5VL__stream_path_index_drop_step() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_path_index_resolve
 *
 * Purpose:     The largest physical step <= current_step carrying a
 *              DsetCreate/Attr entry at path -- "the state of path as of
 *              step current_step". -1 if path never appears at all, or
 *              every occurrence is later than current_step (the object
 *              legitimately doesn't exist yet as of this step).
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_path_index_resolve(H5VL_stream_file_state_t *fs, const char *path, uint64_t current_step,
                                 uint64_t *resolved_step)
{
    size_t                     i, j;
    H5VL_stream_path_steps_t *e;

    if (0 != H5VL__stream_pathmap_find(&fs->path_index_map, path, &i))
        return -1;

    e = &fs->path_index[i];
    for (j = e->n_steps; j-- > 0;)
        if (e->steps[j] <= current_step) {
            *resolved_step = e->steps[j];
            return 0;
        }

    return -1;
} /* end H5VL__stream_path_index_resolve() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_resolve_physical_path
 *
 * Purpose:     Map an application-facing logical path ("/target") to where
 *              the object actually lives in the underlying file
 *              ("/step/<k>/target"), for the largest committed step <= the
 *              file's current one. The two namespaces differ because steps
 *              land group-based, so anything that hands a path to the
 *              *under* VOL by name -- rather than through an already-opened
 *              object -- has to translate first.
 *
 *              Used by the H5R path (H5VL_stream_object_specific()'s
 *              lookup): H5Rcreate_object(fid, "/target") resolves the name
 *              through the under connector, which knows nothing about
 *              logical paths and would report "object doesn't exist".
 *
 *              Only resolves objects from *already committed* steps. An
 *              object created in the currently-open step is deliberately
 *              not found: it does not exist in the underlying file until
 *              end_step() replays the manifest, so there is nothing to make
 *              a reference to yet. That is a real property of deferred
 *              writes, not a lookup bug -- see docs/dev-plan.md's
 *              reference-support findings.
 *
 * Return:      Success:    malloc'd resolved path (caller frees)
 *              Failure:    NULL (no such object as of this step)
 *-------------------------------------------------------------------------
 */
static char *
H5VL__stream_resolve_physical_path(H5VL_stream_file_state_t *fs, const char *logical_path)
{
    uint64_t step;
    char    *resolved;
    size_t   len;

    if (!fs || !logical_path || logical_path[0] != '/')
        return NULL;
    if (H5VL__stream_path_index_resolve(fs, logical_path, fs->current_step, &step) < 0)
        return NULL;

    len = strlen("/step/") + 20 /* digits */ + strlen(logical_path) + 1;
    if (NULL == (resolved = (char *)malloc(len)))
        return NULL;
    snprintf(resolved, len, "/step/%llu%s", (unsigned long long)step, logical_path);
    return resolved;
} /* end H5VL__stream_resolve_physical_path() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_reader_index_one_step
 *
 * Purpose:     Decode one step's .manifest, folding it into fs's indexes.
 *              Verified with flatcc's own generated verifier
 *              (vs_Step_verify_as_root()) rather than trusted blindly: unlike
 *              H5VL__stream_replay_step()'s just-built buffer, this manifest
 *              is coming back from durable storage.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_reader_index_one_step(H5VL_stream_file_state_t *fs, size_t p)
{
    H5VL_loc_params_t loc_params;
    char               path[48]; /* "/step/" + up to 20 digits + "/.manifest" + NUL */
    void              *mds;
    hid_t              dtype = -1, space = -1;
    hssize_t           npoints;
    uint8_t           *buf = NULL;
    vs_Step_table_t    step;
    herr_t             ret_value = -1;

    if (!H5VL__stream_file_under(fs))
        return -1;

    snprintf(path, sizeof(path), "/step/%zu/.manifest", p);

    memset(&loc_params, 0, sizeof(loc_params));
    loc_params.obj_type = H5I_FILE;
    loc_params.type     = H5VL_OBJECT_BY_SELF; /* ignored by dataset_open; name
                                                 * does all the work */

    if (NULL == (mds = H5VLdataset_open(H5VL__stream_file_under(fs), &loc_params, fs->file_under_vol_id, path,
                                         H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL)))
        return -1;

    {
        H5VL_dataset_get_args_t gargs;

        gargs.op_type = H5VL_DATASET_GET_TYPE;
        if (H5VLdataset_get(mds, fs->file_under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        dtype = gargs.args.get_type.type_id;

        gargs.op_type = H5VL_DATASET_GET_SPACE;
        if (H5VLdataset_get(mds, fs->file_under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        space = gargs.args.get_space.space_id;
    }

    if ((npoints = H5Sget_simple_extent_npoints(space)) < 0)
        goto done;
    if (NULL == (buf = (uint8_t *)malloc(npoints ? (size_t)npoints : 1)))
        goto done;

    if (npoints > 0) {
        void *bufp = buf;

        if (H5VLdataset_read(1, &mds, fs->file_under_vol_id, &dtype, &space, &space,
                              H5P_DATASET_XFER_DEFAULT, &bufp, NULL) < 0)
            goto done;
    }

    if (vs_Step_verify_as_root(buf, (size_t)npoints) != 0 || NULL == (step = vs_Step_as_root(buf)))
        goto done;

    {
        flatbuffers_uint64_vec_t lids = vs_Step_logical_ids(step);
        size_t                   n    = lids ? flatbuffers_uint64_vec_len(lids) : 0;
        size_t                   i;

        if (n > 0) {
            if (NULL == (fs->step_logical_ids[p] = (uint64_t *)malloc(n * sizeof(uint64_t))))
                goto done;
            for (i = 0; i < n; i++) {
                uint64_t lid = flatbuffers_uint64_vec_at(lids, i);

                fs->step_logical_ids[p][i] = lid;
                if (H5VL__stream_logical_map_set(fs, lid, (uint64_t)p) < 0)
                    goto done;
            }
            fs->n_logical_per_step[p] = n;
        }
    }

    {
        vs_Entry_vec_t entries = vs_Step_entries(step);
        size_t         n       = entries ? vs_Entry_vec_len(entries) : 0;
        size_t         i;

        for (i = 0; i < n; i++) {
            vs_Entry_table_t e     = vs_Entry_vec_at(entries, i);
            vs_Kind_enum_t   kind  = vs_Entry_kind(e);
            const char      *epath = vs_Entry_path(e);

            if ((kind == vs_Kind_DsetCreate || kind == vs_Kind_Attr || kind == vs_Kind_Link) && epath &&
                H5VL__stream_path_index_add(fs, epath, (uint64_t)p) < 0)
                goto done;
            if (kind == vs_Kind_Link && epath)
                H5VL__stream_path_index_mark_link(fs, epath);
        }
    }

    ret_value = 0;

done:
    if (dtype >= 0)
        H5Tclose(dtype);
    if (space >= 0)
        H5Sclose(space);
    if (mds)
        H5VLdataset_close(mds, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    free(buf);

    return ret_value;
} /* end H5VL__stream_reader_index_one_step() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_reader_build_index
 *
 * Purpose:     Enumerate "/step"'s children, confirm they are exactly
 *              0..n-1 (physical steps are provably contiguous -- end_step()
 *              always does an unconditional physical_step++ after a
 *              successful replay, so a gap or duplicate means this file
 *              wasn't produced by this connector), and decode every step's
 *              manifest into fs's indexes.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_reader_build_index(H5VL_stream_file_state_t *fs)
{
    H5VL_stream_step_collector_t coll;
    H5VL_loc_params_t             loc_params;
    H5VL_link_specific_args_t     largs;
    hsize_t                       idx = 0;
    size_t                        p;

    if (!H5VL__stream_file_under(fs))
        return -1;

    memset(&coll, 0, sizeof(coll));
    memset(&loc_params, 0, sizeof(loc_params));
    loc_params.obj_type                     = H5I_FILE;
    loc_params.type                         = H5VL_OBJECT_BY_NAME;
    loc_params.loc_data.loc_by_name.name    = "/step";
    loc_params.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;

    largs.op_type                = H5VL_LINK_ITER;
    largs.args.iterate.recursive = false;
    largs.args.iterate.idx_type  = H5_INDEX_NAME;
    largs.args.iterate.order     = H5_ITER_INC;
    largs.args.iterate.idx_p     = &idx;
    largs.args.iterate.op        = H5VL__stream_reader_step_iter_cb;
    largs.args.iterate.op_data   = &coll;

    /* A missing /step (zero steps written yet) is the routine case for a
     * freshly created, never-stepped file -- probe quietly, same idiom as
     * H5VL__stream_replay_ensure_group(). */
    {
        H5E_auto2_t old_func;
        void       *old_data;
        hid_t       err_id;
        herr_t      r;

        H5Eget_auto2(H5E_DEFAULT, &old_func, &old_data);
        H5Eset_auto2(H5E_DEFAULT, NULL, NULL);
        err_id = H5Eget_current_stack();
        r = H5VLlink_specific(H5VL__stream_file_under(fs), &loc_params, fs->file_under_vol_id, &largs,
                               H5P_DATASET_XFER_DEFAULT, NULL);
        H5Eset_current_stack(err_id);
        H5Eset_auto2(H5E_DEFAULT, old_func, old_data);

        if (r < 0 || coll.failed) {
            free(coll.steps);
            fs->index_built = 1;
            return 0;
        }
    }

    /* H5_INDEX_NAME iterates alphabetically ("10" < "2"), not numerically --
     * always re-sort before trusting order. */
    qsort(coll.steps, coll.n, sizeof(uint64_t), H5VL__stream_uint64_cmp);

    for (p = 0; p < coll.n; p++)
        if (coll.steps[p] != (uint64_t)p) { /* gap/dup: not our file */
            free(coll.steps);
            return -1;
        }

    fs->n_steps_total = coll.n;
    free(coll.steps);

    if (fs->n_steps_total > 0 &&
        (NULL == (fs->step_logical_ids = (uint64_t **)calloc(fs->n_steps_total, sizeof(uint64_t *))) ||
         NULL == (fs->n_logical_per_step = (size_t *)calloc(fs->n_steps_total, sizeof(size_t)))))
        return -1;

    for (p = 0; p < fs->n_steps_total; p++)
        if (H5VL__stream_reader_index_one_step(fs, p) < 0)
            return -1;

    qsort(fs->logical_map, fs->n_logical_map, sizeof(*fs->logical_map), H5VL__stream_logical_map_cmp);

    fs->index_built = 1;

    return 0;
} /* end H5VL__stream_reader_build_index() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_reader_advance
 *
 * Purpose:     Shared by H5Fbegin_step()-as-reader (has_target=0, advance
 *              sequentially) and H5Fbegin_logical_step() (has_target=1, jump
 *              to a resolved physical step). No such step: fail,
 *              current_step/step_state untouched -- real EOS is a
 *              live-writer concept M3's single-process scope cannot
 *              exercise; see the M3 plan note in H5VLstream.h.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_reader_advance(H5VL_stream_file_state_t *fs, int has_target, uint64_t target_step)
{
    uint64_t next;

    if (!fs->index_built && H5VL__stream_reader_build_index(fs) < 0)
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_manifest_g, "could not read the file's step index", -1);

    next = has_target ? target_step : (fs->step_state == H5F_STEP_READING ? fs->current_step + 1 : 0);

    if (next >= fs->n_steps_total) {
        char msg[200];

        snprintf(msg, sizeof(msg),
                 "no step %llu: the file holds %llu. A step committed after this reader opened the file "
                 "needs it reopened -- the reader's step index does not grow live",
                 (unsigned long long)next, (unsigned long long)fs->n_steps_total);
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, msg, -1);
    }

    fs->current_step = next;
    fs->step_state    = H5F_STEP_READING;

    return 0;
} /* end H5VL__stream_reader_advance() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_reader_open_dataset
 *
 * Purpose:     Resolve name (relative to o, a file or reader-virtual group)
 *              to the largest physical step <= fs->current_step that has it,
 *              and open the real object at "/step/<k>/<abs_path>" directly
 *              through the file root -- never through o's own under_object,
 *              even if o is itself a resolved group, since a reader-mode
 *              group has no single underlying object (M3 plan, "Critical
 *              finding #1"). One H5VLdataset_open() call does the whole
 *              multi-component path; loc_params->type is ignored by the
 *              native connector for datasets/groups (M3 plan, "Critical
 *              finding #3"), so BY_SELF here is conventional, not load-
 *              bearing.
 *
 * Return:      Success:    Pointer to a new (LIVE) dataset wrapper
 *              Failure:    NULL
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_reader_open_dataset(H5VL_stream_t *o, const char *name, hid_t dapl_id, hid_t dxpl_id,
                                  void **req)
{
    H5VL_stream_file_state_t *fs = o->file_state;
    char                      *abs_path, *resolved;
    uint64_t                   step;
    size_t                     resolved_len;
    void                      *under;
    H5VL_stream_t             *dset;
    H5VL_loc_params_t          loc_params;

    /* Resolution routes through the file root, which is gone once the file
     * wrapper closed -- see H5VL__stream_file_under(). */
    if (!H5VL__stream_file_under(fs)) {
        H5VL_STREAM_ERR(H5VL_stream_err_step_g,
                        "cannot resolve an object against a step: the file has been closed, and a "
                        "reader resolves every open through the file root rather than through the "
                        "handle it was asked on");
        return NULL;
    }

    if (NULL == (abs_path = H5VL__stream_child_path(o->path, name)))
        return NULL;

    if (H5VL__stream_path_index_resolve(fs, abs_path, fs->current_step, &step) < 0) {
        free(abs_path); /* legitimately doesn't exist yet as of this step */
        return NULL;
    }

    resolved_len = strlen("/step/") + 20 /* digits */ + strlen(abs_path) + 1;
    if (NULL == (resolved = (char *)malloc(resolved_len))) {
        free(abs_path);
        return NULL;
    }
    snprintf(resolved, resolved_len, "/step/%llu%s", (unsigned long long)step, abs_path);

    memset(&loc_params, 0, sizeof(loc_params));
    loc_params.obj_type = H5I_FILE;
    loc_params.type     = H5VL_OBJECT_BY_SELF;

    under = H5VLdataset_open(H5VL__stream_file_under(fs), &loc_params, fs->file_under_vol_id, resolved, dapl_id,
                              dxpl_id, req);
    free(resolved);
    if (!under) {
        free(abs_path);
        return NULL;
    }

    if (NULL == (dset = H5VL_stream_new_obj(under, fs->file_under_vol_id))) {
        H5VLdataset_close(under, fs->file_under_vol_id, dxpl_id, NULL);
        free(abs_path);
        return NULL;
    }
    dset->file_state = fs;
    H5VL__stream_file_state_incref(fs);
    dset->path = abs_path; /* the LOGICAL path, not the physical /step/<k>/
                             * form -- so a further child opened on this
                             * dataset (not applicable to datasets today, but
                             * kept consistent with groups/attrs) resolves
                             * correctly rather than double-prefixing. */

    if (req && *req)
        *req = H5VL_stream_new_obj(*req, fs->file_under_vol_id);

    return (void *)dset;
} /* end H5VL__stream_reader_open_dataset() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_reader_open_attr
 *
 * Purpose:     Same idea as H5VL__stream_reader_open_dataset(), but for
 *              attributes: resolves via the "@"-joined manifest path
 *              (H5VL__stream_attr_path()), then opens using
 *              H5VL_OBJECT_BY_NAME against the resolved parent's physical
 *              path -- required because, unlike dataset/group opens, the
 *              native connector's attribute open *does* need two separate
 *              name levels (M3 plan, "Critical finding #3"): the parent
 *              object's path, and the attribute's own leaf name, which
 *              can't itself contain '/'.
 *
 * Return:      Success:    Pointer to a new (LIVE) attribute wrapper
 *              Failure:    NULL
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_reader_open_attr(H5VL_stream_t *o, const char *name, hid_t aapl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_file_state_t *fs = o->file_state;
    char                      *abs_path, *full_parent;
    const char                *at;
    uint64_t                   step;
    size_t                     full_parent_len;
    void                      *under;
    H5VL_stream_t             *attr;
    H5VL_loc_params_t          loc_params;

    /* Same file-root routing as the dataset path above. */
    if (!H5VL__stream_file_under(fs)) {
        H5VL_STREAM_ERR(H5VL_stream_err_step_g,
                        "cannot resolve an attribute against a step: the file has been closed");
        return NULL;
    }

    if (NULL == (abs_path = H5VL__stream_attr_path(o->path, name)))
        return NULL;

    if (H5VL__stream_path_index_resolve(fs, abs_path, fs->current_step, &step) < 0) {
        free(abs_path);
        return NULL;
    }

    at = strrchr(abs_path, '@'); /* always present -- H5VL__stream_attr_path() inserts it */

    full_parent_len = strlen("/step/") + 20 + (size_t)(at - abs_path) + 1;
    if (NULL == (full_parent = (char *)malloc(full_parent_len))) {
        free(abs_path);
        return NULL;
    }
    snprintf(full_parent, full_parent_len, "/step/%llu%.*s", (unsigned long long)step, (int)(at - abs_path),
              abs_path);

    memset(&loc_params, 0, sizeof(loc_params));
    loc_params.obj_type                     = H5I_FILE;
    loc_params.type                         = H5VL_OBJECT_BY_NAME;
    loc_params.loc_data.loc_by_name.name    = full_parent;
    loc_params.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;

    under = H5VLattr_open(H5VL__stream_file_under(fs), &loc_params, fs->file_under_vol_id, at + 1, aapl_id, dxpl_id,
                          req);
    free(full_parent);
    if (!under) {
        free(abs_path);
        return NULL;
    }

    if (NULL == (attr = H5VL_stream_new_obj(under, fs->file_under_vol_id))) {
        H5VLattr_close(under, fs->file_under_vol_id, dxpl_id, NULL);
        free(abs_path);
        return NULL;
    }
    attr->file_state = fs;
    H5VL__stream_file_state_incref(fs);
    attr->path = abs_path;

    if (req && *req)
        *req = H5VL_stream_new_obj(*req, fs->file_under_vol_id);

    return (void *)attr;
} /* end H5VL__stream_reader_open_attr() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_build_manifest
 *
 * Purpose:     M7: split out of what was the first half of
 *              H5VL__stream_replay_step() (still below, now a thin
 *              build-then-replay wrapper) so M7's Spill policy can build a
 *              step's manifest+payload bytes without paying for the second
 *              half -- the real H5Dcreate2()/H5Awrite() etc. calls that
 *              would touch the (possibly congested) shared file, which is
 *              exactly the cost Spill exists to defer. Encodes fs's pending
 *              entries into a flatcc Step manifest exactly as before; see
 *              H5VL__stream_replay_manifest()'s comment for the decode half.
 *
 * Return:      Success:    0, with *out_manifest_buf/*out_payload_buf newly
 *                          allocated (caller frees: flatcc_builder_free() for
 *                          the former, free() for the latter)
 *              Failure:    -1, *out_manifest_buf/*out_payload_buf untouched
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_build_manifest(H5VL_stream_file_state_t *fs, uint8_t **out_manifest_buf,
                              size_t *out_manifest_len, uint8_t **out_payload_buf, size_t *out_payload_len,
                              int want_payload_buf)
{
    flatcc_builder_t B;
    int               builder_ready = 0;
    vs_Entry_ref_t   *entry_refs    = NULL;
    uint8_t          *payload_buf   = NULL;
    size_t            payload_cap   = 0;
    size_t            payload_len   = 0;
    uint8_t          *manifest_buf  = NULL;
    size_t            manifest_len  = 0;
    unsigned          maj, minor, rel;
    size_t            i;
    herr_t            ret_value = 0;

    if (NULL ==
        (entry_refs = (vs_Entry_ref_t *)malloc((fs->n_pending ? fs->n_pending : 1) * sizeof(vs_Entry_ref_t)))) {
        ret_value = -1;
        goto done;
    }

    flatcc_builder_init(&B);
    builder_ready = 1;

    /* Pass 1: encode each pending entry's blobs, build its flatcc Entry, and
     * append its payload bytes to one contiguous buffer -- payload_off/len
     * index into it, the schema's "payload stored outside the flatbuffer"
     * design (dev-plan.md's Step manifest section). */
    for (i = 0; i < fs->n_pending; i++) {
        H5VL_stream_pending_entry_t *pe        = &fs->pending[i];
        uint8_t                     *type_enc  = NULL;
        uint8_t                     *space_enc = NULL;
        uint8_t                     *dcpl_enc  = NULL;
        size_t                       type_len  = 0;
        size_t                       space_len = 0;
        size_t                       dcpl_len  = 0;
        uint64_t                     this_off  = (uint64_t)payload_len;

        if (H5VL__stream_encode_type(pe->type_id, &type_enc, &type_len) < 0 ||
            H5VL__stream_encode_space(pe->space_id, &space_enc, &space_len) < 0 ||
            (pe->dcpl_id >= 0 && H5VL__stream_encode_dcpl(pe->dcpl_id, &dcpl_enc, &dcpl_len) < 0)) {
            free(type_enc);
            free(space_enc);
            free(dcpl_enc);
            ret_value = -1;
            goto done;
        }

        /* dev-plan.md's residual risks: a DsetWrite's type never changes
         * across steps for a given path, so once this exact type_enc has
         * already been sent for pe->path, omit it here (see
         * H5VL__stream_type_cache_lookup()'s comment for the wire-format
         * reasoning) instead of re-persisting the same bytes to
         * /step/<n>/.manifest every step. DsetCreate/Attr entries are
         * unaffected -- they only ever happen once per object, so there is
         * nothing to cache for them. */
        if (pe->kind == vs_Kind_DsetWrite) {
            size_t          cached_len = 0;
            const uint8_t *cached     = H5VL__stream_type_cache_lookup(fs->write_type_cache,
                                                                        &fs->write_type_map, pe->path,
                                                                        &cached_len);

            if (cached && cached_len == type_len && (type_len == 0 || 0 == memcmp(cached, type_enc, type_len))) {
                free(type_enc);
                type_enc = NULL;
                type_len = 0;
            }
            else if (H5VL__stream_type_cache_upsert(&fs->write_type_cache, &fs->n_write_type_cache,
                                                      &fs->cap_write_type_cache, &fs->write_type_map,
                                                      pe->path, type_enc, type_len) < 0) {
                free(type_enc);
                free(space_enc);
                free(dcpl_enc);
                ret_value = -1;
                goto done;
            }
        }

        if (pe->payload_len > 0 && !want_payload_buf) {
            /* Nobody needs the concatenated copy -- just keep the running
             * offset so each Entry still records a truthful payload_off, and
             * let replay read the bytes from the pending entry itself. See
             * this function's comment. */
            payload_len += pe->payload_len;
        }
        else if (pe->payload_len > 0) {
            if (payload_len + pe->payload_len > payload_cap) {
                size_t   new_cap = payload_cap ? payload_cap * 2 : 4096;
                uint8_t *grown;

                while (new_cap < payload_len + pe->payload_len)
                    new_cap *= 2;
                if (NULL == (grown = (uint8_t *)realloc(payload_buf, new_cap))) {
                    free(type_enc);
                    free(space_enc);
                    free(dcpl_enc);
                    ret_value = -1;
                    goto done;
                }
                payload_buf = grown;
                payload_cap = new_cap;
            }
            memcpy(payload_buf + payload_len, pe->payload, pe->payload_len);
            payload_len += pe->payload_len;
        }

        vs_Entry_start(&B);
        vs_Entry_kind_add(&B, (vs_Kind_enum_t)pe->kind);
        vs_Entry_path_create_str(&B, pe->path);
        if (type_enc) /* NULL/0 here means: identical to the cache, omitted -- see above */
            vs_Entry_type_enc_create(&B, type_enc, type_len);
        vs_Entry_space_enc_create(&B, space_enc, space_len);
        if (dcpl_enc)
            vs_Entry_dcpl_enc_create(&B, dcpl_enc, dcpl_len);
        vs_Entry_form_add(&B, vs_Payload_Raw);
        vs_Entry_payload_off_add(&B, this_off);
        vs_Entry_payload_len_add(&B, (uint64_t)pe->payload_len);
        entry_refs[i] = vs_Entry_end(&B);

        free(type_enc);
        free(space_enc);
        free(dcpl_enc);
    }

    H5get_libversion(&maj, &minor, &rel);

    vs_Step_start_as_root(&B);
    vs_Step_physical_step_add(&B, fs->physical_step);
    if (fs->n_logical > 0)
        vs_Step_logical_ids_create(&B, fs->logical_ids, fs->n_logical);
    vs_Step_wall_time_ns_add(&B, fs->wall_time_ns);
    vs_Step_hdf5_version_add(&B, (uint32_t)(maj * 1000000u + minor * 1000u + rel));
    if (fs->n_pending > 0)
        vs_Step_entries_create(&B, entry_refs, fs->n_pending);
    vs_Step_payload_bytes_add(&B, (uint64_t)payload_len);
    vs_Step_end_as_root(&B);

    if (NULL == (manifest_buf = (uint8_t *)flatcc_builder_finalize_buffer(&B, &manifest_len))) {
        ret_value = -1;
        goto done;
    }

    *out_manifest_buf = manifest_buf;
    *out_manifest_len = manifest_len;
    *out_payload_buf  = payload_buf;
    *out_payload_len  = payload_len;
    manifest_buf      = NULL; /* ownership moved to the caller */
    payload_buf       = NULL;

done:
    if (manifest_buf)
        flatcc_builder_free(manifest_buf);
    if (builder_ready)
        flatcc_builder_clear(&B);
    free(entry_refs);
    free(payload_buf);

    return ret_value;
} /* end H5VL__stream_build_manifest() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_space_1d_bounds
 *
 * Purpose:     M8.5. The 1-D element range [*start, *start + *count) space_id
 *              covers, for subscription routing (H5Fsubscribe()'s handler
 *              and the DsetWrite/Attr push hooks in
 *              H5VL__stream_replay_manifest()). Routing is expressed in flat
 *              element indices, so an N-D selection has to be *linearized*
 *              against the dataspace's own extent -- row-major, matching
 *              HDF5's own element ordering.
 *
 *              This originally used H5Sget_select_bounds()'s dimension-0
 *              low/high directly as element indices. For a genuinely 1-D
 *              dataspace that is the same thing (the stride below is 1) and
 *              every subscription test in the suite was 1-D, so it went
 *              unnoticed. For rank >= 2 it is simply wrong: dimension 0
 *              indexes rows, not elements, so subscribing to row 0 of a
 *              ROWS x COLS dataset produced the range [0, 1) -- one element
 *              instead of the COLS-wide row actually asked for, and the
 *              subscriber was silently served a fraction of its
 *              subscription. Caught by test/t_subvolume_nd.c.
 *
 *              The range returned is the smallest flat span *containing*
 *              the selection's bounding box. For a selection that is not
 *              contiguous in row-major order (a column, say) that span is
 *              wider than the selection itself, so a subscriber can receive
 *              a superset of what it asked for. That is deliberate:
 *              over-sending is a routing inefficiency, while under-sending
 *              is data loss. Narrowing it needs per-chunk or per-block
 *              routing -- see docs/dev-plan.md.
 *
 *              H5Sget_select_bounds() writes one array entry per dimension,
 *              so for a SCALAR dataspace (rank 0 -- H5S_SCALAR, the natural
 *              shape for an attribute) it writes nothing at all into
 *              low[0]/high[0], which would otherwise be read as
 *              uninitialized stack garbage (found by actually running the
 *              attribute-push test this function exists for -- see
 *              project_m8_status.md). Scalar is treated as exactly one
 *              element at index 0.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_space_1d_bounds(hid_t space_id, uint64_t *start, uint64_t *count)
{
    hsize_t low[H5S_MAX_RANK], high[H5S_MAX_RANK], dims[H5S_MAX_RANK];
    uint64_t flat_low = 0, flat_high = 0, stride = 1;
    int      rank, d;

    if (H5Sget_simple_extent_type(space_id) == H5S_SCALAR) {
        *start = 0;
        *count = 1;
        return 0;
    }

    if ((rank = H5Sget_simple_extent_dims(space_id, dims, NULL)) < 0)
        return -1;
    if (rank == 0) { /* extent-less but not H5S_SCALAR -- treat as one element */
        *start = 0;
        *count = 1;
        return 0;
    }
    if (H5Sget_select_bounds(space_id, low, high) < 0)
        return -1;

    /* Row-major: the fastest-varying dimension is the last, so accumulate
     * strides from the back. */
    for (d = rank - 1; d >= 0; d--) {
        flat_low += (uint64_t)low[d] * stride;
        flat_high += (uint64_t)high[d] * stride;
        stride *= (uint64_t)dims[d];
    }

    *start = flat_low;
    *count = flat_high - flat_low + 1;
    return 0;
} /* end H5VL__stream_space_1d_bounds() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_space_flat_runs_range
 *
 * Purpose:     Decompose a dataspace selection into the maximal *contiguous
 *              flat element runs* it covers, in the same row-major order
 *              HDF5 packs the corresponding memory buffer, restricted to
 *              the flat range [range_start, range_end).
 *
 *              Subscription pushes describe their payload as one flat range
 *              [elem_start, elem_start + elem_count), with the payload's
 *              bytes contiguous from elem_start. That description is only
 *              truthful when the write's own selection is itself one
 *              contiguous flat run. It is for a whole-dataset write, and
 *              for a slab of leading dimensions -- but not, say, for a
 *              column of a 2-D dataset, whose N elements are strided across
 *              the extent. Pushing those N packed values labelled as
 *              [first_element, first_element + N) tells the subscriber they
 *              belong at consecutive flat indices, where all but the first
 *              are simply somewhere else. Splitting into runs and pushing
 *              each separately makes every push's claim true, and needs no
 *              wire change: the receiving queue already delivers pushes one
 *              at a time, each with its own range.
 *
 *              runs[i] = {flat_start, n_elements}, and consecutive runs'
 *              element counts also give the offsets into the packed buffer
 *              (run 0 starts at buffer element 0, run 1 at run 0's length,
 *              and so on), which is what lets the caller slice the payload
 *              without re-deriving the selection.
 *
 *              Handles the hyperslab and all-elements cases; a point or
 *              irregular selection reports 0 runs, which the caller treats
 *              as "cannot describe this truthfully" rather than guessing.
 *
 *              Two properties matter to callers and are load-bearing:
 *
 *              - Runs that abut in flat order are MERGED. A selection
 *                spanning whole rows is one run, not one per row, so a
 *                whole-dataset or leading-slab write costs a single push
 *                and a single unit of budget.
 *              - Clipping to [range_start, range_end) happens BEFORE
 *                max_runs is consulted, so a run outside the range costs
 *                nothing. The budget therefore bounds the complexity of
 *                the ANSWER rather than of the selection it was derived
 *                from. Pass [0, UINT64_MAX) -- or call
 *                H5VL__stream_space_flat_runs() -- for the whole thing.
 *
 * Return:      Number of runs written to runs[] (<= max_runs), 0 if the
 *              selection does not intersect the range at all, or -1 on
 *              error or if the clipped decomposition needs more than
 *              max_runs.
 *-------------------------------------------------------------------------
 */
/* Cap on how many contiguous runs one write is split into for subscription
 * pushes. A whole-dataset or slab write is 1 run; a strided write is one per
 * row of the selection. The cap bounds a pathological selection turning a
 * single write into an unbounded burst of RPCs -- beyond it the push is
 * skipped entirely (the data is still durably written either way). */

static int
H5VL__stream_space_flat_runs_range(hid_t space_id, uint64_t range_start, uint64_t range_end,
                                   H5VL_stream_flat_run_t *runs, int max_runs)
{
    hsize_t  dims[H5S_MAX_RANK], stride[H5S_MAX_RANK];
    hsize_t *blocks = NULL;
    hssize_t nblocks;
    int      rank, d, n_runs = 0;
    H5S_sel_type sel;

    if (!runs || max_runs <= 0)
        return -1;
    if (H5Sget_simple_extent_type(space_id) == H5S_SCALAR) {
        if (range_start > 0 || range_end == 0)
            return 0;
        runs[0].start = 0;
        runs[0].count = 1;
        return 1;
    }
    if ((rank = H5Sget_simple_extent_dims(space_id, dims, NULL)) <= 0)
        return -1;

    /* Row-major strides: last dimension varies fastest. */
    stride[rank - 1] = 1;
    for (d = rank - 2; d >= 0; d--)
        stride[d] = stride[d + 1] * dims[d + 1];

    sel = H5Sget_select_type(space_id);

    if (sel == H5S_SEL_ALL) {
        hssize_t npoints = H5Sget_select_npoints(space_id);
        uint64_t cs, ce;

        if (npoints < 0)
            return -1;
        cs = (range_start > 0) ? range_start : 0;
        ce = ((uint64_t)npoints < range_end) ? (uint64_t)npoints : range_end;
        if (cs >= ce)
            return 0;
        runs[0].start = cs;
        runs[0].count = ce - cs;
        return 1;
    }
    if (sel != H5S_SEL_HYPERSLABS)
        return -1; /* points/irregular -- caller decides what to do */

    if ((nblocks = H5Sget_select_hyper_nblocks(space_id)) <= 0)
        return -1;
    if (NULL == (blocks = (hsize_t *)malloc((size_t)nblocks * 2 * (size_t)rank * sizeof(hsize_t))))
        return -1;
    if (H5Sget_select_hyper_blocklist(space_id, 0, (hsize_t)nblocks, blocks) < 0) {
        free(blocks);
        return -1;
    }

    /* Each block is [start_coords..end_coords] inclusive. Within a block the
     * last dimension is contiguous, so it contributes one run per
     * combination of the leading coordinates -- before the two refinements
     * below, which is why a full-width block used to cost one run per row. */
    for (hssize_t b = 0; b < nblocks; b++) {
        const hsize_t *bs = blocks + (size_t)b * 2 * (size_t)rank;
        const hsize_t *be = bs + rank;
        hsize_t        cur[H5S_MAX_RANK];
        uint64_t       run_len = (uint64_t)(be[rank - 1] - bs[rank - 1] + 1);
        int            carry;

        for (d = 0; d < rank; d++)
            cur[d] = bs[d];

        /* The walk below is one step per leading coordinate, which a
         * selection made against an unbounded first dimension -- a
         * subscription following a growing dataset -- makes ~2**60 steps
         * long. Two shortcuts keep it proportional to the answer: */
        if (rank > 1 && stride[0] > 0) {
            int full = 1;

            for (d = 1; d < rank; d++)
                if (bs[d] != 0 || be[d] != dims[d] - 1)
                    full = 0;
            if (full) {
                /* spanning every trailing dimension, the block is one run */
                uint64_t cs = (uint64_t)bs[0] * (uint64_t)stride[0];
                uint64_t ce = ((uint64_t)be[0] + 1) * (uint64_t)stride[0];

                if (cs < range_start)
                    cs = range_start;
                if (ce > range_end)
                    ce = range_end;
                if (cs >= ce)
                    continue;
                if (n_runs > 0 && runs[n_runs - 1].start + runs[n_runs - 1].count == cs)
                    runs[n_runs - 1].count += ce - cs;
                else {
                    if (n_runs >= max_runs) {
                        free(blocks);
                        return -1;
                    }
                    runs[n_runs].start = cs;
                    runs[n_runs].count = ce - cs;
                    n_runs++;
                }
                continue;
            }
            /* otherwise start at the first row the range reaches: every
             * element of an earlier row is before range_start */
            if ((uint64_t)cur[0] < range_start / (uint64_t)stride[0])
                cur[0] = (hsize_t)(range_start / (uint64_t)stride[0]);
            if (cur[0] > be[0])
                continue;
        }

        for (;;) {
            uint64_t flat = 0;
            uint64_t cs, ce;

            /* ...and stop at the first row past it: the walk only ascends */
            if (rank > 1 && stride[0] > 0 && (uint64_t)cur[0] * (uint64_t)stride[0] >= range_end)
                break;

            for (d = 0; d < rank; d++)
                flat += (uint64_t)cur[d] * (uint64_t)stride[d];

            /* Clip to the caller's range BEFORE the cap is consulted. A run
             * outside the range contributes nothing and must therefore cost
             * nothing: charging it against max_runs makes the budget scale
             * with the size of the whole OBJECT rather than with the size of
             * the range being asked about, which is how an across-track band
             * over a tall swath used to be rejected for being complex
             * globally while being a single run in every range it was ever
             * evaluated against. Callers wanting the undipped decomposition
             * pass [0, UINT64_MAX) and are unaffected. */
            cs = (flat > range_start) ? flat : range_start;
            ce = (flat + run_len < range_end) ? flat + run_len : range_end;
            if (cs >= ce)
                goto next_run;

            /* Merge runs that abut in flat order. The odometer walks a block
             * in ascending flat order, so a block spanning its whole last
             * dimension emits rows that are flat-contiguous with each other
             * and collapse to one run -- which is what a whole-dataset or
             * leading-slab write actually is. Without this a 32-row scan
             * became 32 pushes, and consumed 32 units of a budget it needed
             * one of. Strict adjacency only, so an out-of-order blocklist
             * merely fails to merge rather than producing a wrong run. */
            if (n_runs > 0 && runs[n_runs - 1].start + runs[n_runs - 1].count == cs) {
                runs[n_runs - 1].count += ce - cs;
            }
            else {
                if (n_runs >= max_runs) {
                    free(blocks);
                    return -1;
                }
                runs[n_runs].start = cs;
                runs[n_runs].count = ce - cs;
                n_runs++;
            }

next_run:
            /* Advance the leading coordinates (all but the last, which the
             * run itself spans), odometer-style. */
            carry = 1;
            for (d = rank - 2; d >= 0 && carry; d--) {
                if (cur[d] < be[d]) {
                    cur[d]++;
                    carry = 0;
                }
                else
                    cur[d] = bs[d];
            }
            if (carry) /* rolled over every leading dimension -- block done */
                break;
            if (rank == 1)
                break;
        }
    }

    free(blocks);
    return n_runs;
} /* end H5VL__stream_space_flat_runs_range() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_space_flat_runs
 *
 * Purpose:     The whole-selection decomposition: every run, unclipped.
 *              What the write and capture paths want, since their runs
 *              double as offsets into the packed write buffer and so must
 *              account for every selected element.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_space_flat_runs(hid_t space_id, H5VL_stream_flat_run_t *runs, int max_runs)
{
    return H5VL__stream_space_flat_runs_range(space_id, 0, UINT64_MAX, runs, max_runs);
} /* end H5VL__stream_space_flat_runs() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_mem_sel_is_packed
 *
 * Purpose:     Whether mem_space selects exactly "the first n_elem elements,
 *              contiguous from the buffer's start" -- the one shape a plain
 *              memcpy out of the caller's buffer already captures correctly.
 *
 *              H5S_ALL and a simple dataspace with no selection applied are
 *              the common cases and both answer yes, so the ordinary capture
 *              path stays a single memcpy with no decomposition work.
 *
 * Return:      Non-zero if packed, 0 if it must be gathered (or cannot be
 *              described, which the caller treats the same way).
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_mem_sel_is_packed(hid_t mem_space, size_t n_elem)
{
    H5VL_stream_flat_run_t run;

    if (mem_space == H5S_ALL)
        return 1;
    if (H5Sget_select_type(mem_space) == H5S_SEL_ALL)
        return 1;
    if (H5VL__stream_space_flat_runs(mem_space, &run, 1) != 1)
        return 0;

    return (run.start == 0 && run.count == (uint64_t)n_elem);
} /* end H5VL__stream_mem_sel_is_packed() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_gather_mem
 *
 * Purpose:     Pack the elements mem_space selects out of buf into out, in
 *              HDF5's own row-major element order -- which is exactly the
 *              order replay hands them back, since replay writes through a
 *              simple n_elem-element memory space (see
 *              H5VL__stream_replay_manifest()'s DsetWrite branch).
 *
 *              The capture path used to memcpy the leading n_elem elements
 *              unconditionally, never reading mem_space_id at all. That is
 *              right only for a memory selection that IS the leading n_elem
 *              elements -- which every test in the suite happened to build
 *              (H5Screate_simple() sized to match the file selection, no
 *              selection applied), and which the ordinary ghosted-array idiom
 *              -- a large buffer with a hyperslab over its interior, how
 *              every stencil code hands HDF5 its data -- is not. Against that
 *              idiom the connector captured the halo instead of the data and
 *              returned success: an 8-element dataset written from offset 4
 *              of a 16-element buffer replayed as elements 0..7. The same
 *              write produced correct bytes unbracketed and wrong bytes
 *              inside a step, which inverts M1's own byte-identity promise --
 *              bracketing the write was what corrupted it. Found by writing
 *              the ghosted-array case, not by reading the code.
 *
 *              A selection this cannot describe run by run (point or
 *              irregular selections, or more runs than the cap) fails rather
 *              than falling back to the old memcpy. That inverts the routing
 *              code's over-send-rather-than-under-send rule, deliberately:
 *              over-sending on the wire is inefficiency a subscriber absorbs,
 *              but guessing here writes wrong values into the file, where
 *              nothing downstream can detect or undo it.
 *
 * Return:      Success:    0, with n_elem elements packed into out
 *              Failure:    -1 (out is left partially written; every caller
 *                          discards the whole pending entry on failure)
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_gather_mem(const void *buf, hid_t mem_space, size_t elem_size, size_t n_elem, uint8_t *out)
{
    H5VL_stream_flat_run_t runs[H5VL_STREAM_MAX_PUSH_RUNS];
    int                    n_runs, r;
    size_t                 done = 0;

    if (!buf || !out || elem_size == 0)
        return -1;

    /* The packed case, unchanged from before this function existed. */
    if (H5VL__stream_mem_sel_is_packed(mem_space, n_elem)) {
        memcpy(out, buf, n_elem * elem_size);
        return 0;
    }

    if ((n_runs = H5VL__stream_space_flat_runs(mem_space, runs, H5VL_STREAM_MAX_PUSH_RUNS)) < 0)
        return -1;

    for (r = 0; r < n_runs; r++) {
        /* The memory and file selections must agree on element count -- HDF5
         * enforces that for the write itself, so a mismatch here means the
         * two spaces were resolved inconsistently rather than that the caller
         * erred. Refuse either way. */
        if (done + (size_t)runs[r].count > n_elem)
            return -1;

        memcpy(out + done * elem_size, (const uint8_t *)buf + (size_t)runs[r].start * elem_size,
               (size_t)runs[r].count * elem_size);
        done += (size_t)runs[r].count;
    }

    return (done == n_elem) ? 0 : -1;
} /* end H5VL__stream_gather_mem() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_carry_forward_resized
 *
 * Purpose:     Closes test/t_dset_resize.c's case 3: a live object resized
 *              (H5VL_stream_dataset_specific()'s deferred SET_EXTENT) and
 *              then written with only the NEW tail, not a full rewrite --
 *              the tail-append pattern benchmark/adios2_compare/
 *              adios2_bench.cpp uses on the ADIOS2 side, and the one this
 *              connector's O(N^2) total-bytes-per-run cost (docs/dev-plan.md's
 *              benchmark section) can only drop to O(N) for.
 *
 *              Every step's synthesized copy (H5VL__stream_step_create_
 *              index()) is created fresh and populated only from that
 *              step's own captured write(s), so a tail-only write left the
 *              carried-forward head at HDF5's fill value. This runs once
 *              per DsetCreate entry, AFTER the main replay loop finishes
 *              (every replay_under[] object exists and every entry's own
 *              write has already landed), and reads the PREVIOUS step's
 *              own committed copy -- found via H5VL__stream_path_index_
 *              resolve(), which every writer-side replay already populates
 *              for reference resolution, so no new bookkeeping was needed
 *              -- to fill in the region this step never touched.
 *
 *              Zero-waste gate, not a set-difference computation: sums
 *              this step's own DsetWrite entries for the same path and
 *              only proceeds when that total exactly equals the growth
 *              (new extent - old extent). A full rewrite (0..new-1) has a
 *              total equal to the WHOLE new extent, not the growth alone,
 *              so it fails this check and is skipped -- correctly, since
 *              it already has no gap to fill and paying for a redundant
 *              read-and-copy would only slow down case 1's already-
 *              complete pattern. Anything else (multiple non-contiguous
 *              writes, a write that does not start exactly at the old
 *              extent's end) is left at today's documented gap rather
 *              than risked: an imprecise partial copy landing at the
 *              wrong indices would be worse than the fill-value absence
 *              already documented and tested.
 *
 *              Best-effort throughout, matching every other opportunistic
 *              path in this connector (payload compression, the zero-copy
 *              refilter path): failing to open the previous step's copy,
 *              a type/rank mismatch, or an allocation failure all just
 *              skip carry-forward for that path rather than failing the
 *              step's replay -- the gap this closes was never a
 *              correctness bug, so nothing here is allowed to become one.
 *
 *              Scoped to 1-D, matching every resize-adjacent test and
 *              real use case (an unlimited leading dimension is the
 *              ordinary growing-array shape); an N-D resize is left at
 *              today's gap rather than guessed at.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_carry_forward_resized(H5VL_stream_t *file_obj, vs_Entry_vec_t entries, size_t n_entries,
                                     void **replay_under, uint64_t physical_step)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;
    size_t                     i;

    if (physical_step == 0 || !entries)
        return 0; /* nothing can precede the very first step */

    for (i = 0; i < n_entries; i++) {
        vs_Entry_table_t e    = vs_Entry_vec_at(entries, i);
        const char        *path = vs_Entry_path(e);
        uint64_t           prev_step;
        hid_t              new_space = -1, prev_space = -1, dtype = -1;
        void              *prev_ds = NULL;
        hsize_t            new_dims[1] = {0}, old_dims[1] = {0};
        hssize_t           written_total = 0;
        size_t             j;

        if (vs_Entry_kind(e) != vs_Kind_DsetCreate || !path || !replay_under[i])
            continue;

        /* No prior step ever had this path: either this is the path's
         * very first materialization (nothing to carry forward from), or
         * a lookup failure -- either way, correctly nothing to do. */
        if (H5VL__stream_path_index_resolve(fs, path, physical_step - 1, &prev_step) < 0)
            continue;

        {
            H5VL_dataset_get_args_t gargs;

            memset(&gargs, 0, sizeof(gargs));
            gargs.op_type = H5VL_DATASET_GET_SPACE;
            if (H5VLdataset_get(replay_under[i], file_obj->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT,
                                  NULL) < 0)
                continue;
            new_space = gargs.args.get_space.space_id;
        }
        if (H5Sget_simple_extent_ndims(new_space) != 1) { /* 1-D only, documented scope */
            H5Sclose(new_space);
            continue;
        }
        H5Sget_simple_extent_dims(new_space, new_dims, NULL);
        H5Sclose(new_space);

        /* Sum this step's own write(s) for the same path -- the zero-waste
         * gate below decides from this whether there is a gap to fill. */
        for (j = 0; j < n_entries; j++) {
            vs_Entry_table_t we    = vs_Entry_vec_at(entries, j);
            const char        *wpath = vs_Entry_path(we);

            if (vs_Entry_kind(we) != vs_Kind_DsetWrite || !wpath || strcmp(wpath, path) != 0)
                continue;
            {
                flatbuffers_uint8_vec_t wspace_enc = vs_Entry_space_enc(we);
                hid_t                    wspace     = wspace_enc ? H5Sdecode(wspace_enc) : -1;

                if (wspace >= 0) {
                    hssize_t np = H5Sget_select_npoints(wspace);

                    if (np > 0)
                        written_total += np;
                    H5Sclose(wspace);
                }
            }
        }

        /* Open the previous step's own copy: what to carry forward from,
         * and its real extent (old_dims[0]) for the zero-waste gate. */
        {
            char               *full_path;
            size_t              full_len;
            H5VL_loc_params_t  loc_params;
            char                prev_root[32];

            snprintf(prev_root, sizeof(prev_root), "/step/%llu", (unsigned long long)prev_step);
            full_len = strlen(prev_root) + strlen(path) + 1;
            if (NULL == (full_path = (char *)malloc(full_len)))
                continue;
            snprintf(full_path, full_len, "%s%s", prev_root, path);

            memset(&loc_params, 0, sizeof(loc_params));
            loc_params.obj_type = H5I_FILE;
            loc_params.type     = H5VL_OBJECT_BY_SELF;

            prev_ds = H5VLdataset_open(file_obj->under_object, &loc_params, file_obj->under_vol_id,
                                        full_path, H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT,
                                        NULL);
            free(full_path);
        }
        if (!prev_ds)
            continue; /* best-effort: leave the documented fill-value gap */

        {
            H5VL_dataset_get_args_t gargs;

            memset(&gargs, 0, sizeof(gargs));
            gargs.op_type = H5VL_DATASET_GET_SPACE;
            if (H5VLdataset_get(prev_ds, file_obj->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) <
                0) {
                H5VLdataset_close(prev_ds, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                continue;
            }
            prev_space = gargs.args.get_space.space_id;
        }
        if (H5Sget_simple_extent_ndims(prev_space) != 1) {
            H5Sclose(prev_space);
            H5VLdataset_close(prev_ds, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            continue;
        }
        H5Sget_simple_extent_dims(prev_space, old_dims, NULL);

        /* The zero-waste gate: only proceed when this step's own writes
         * for the path cover EXACTLY the growth, no more, no less. A full
         * rewrite's total equals new_dims[0] (the whole new extent), not
         * new_dims[0] - old_dims[0], so it is correctly skipped here. */
        if (new_dims[0] <= old_dims[0] || written_total != (hssize_t)(new_dims[0] - old_dims[0])) {
            H5Sclose(prev_space);
            H5VLdataset_close(prev_ds, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            continue;
        }

        {
            H5VL_dataset_get_args_t tgargs;

            memset(&tgargs, 0, sizeof(tgargs));
            tgargs.op_type = H5VL_DATASET_GET_TYPE;
            if (H5VLdataset_get(prev_ds, file_obj->under_vol_id, &tgargs, H5P_DATASET_XFER_DEFAULT, NULL) >=
                0)
                dtype = tgargs.args.get_type.type_id;
        }
        if (dtype < 0) {
            H5Sclose(prev_space);
            H5VLdataset_close(prev_ds, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            continue;
        }

        {
            size_t elem_size = H5Tget_size(dtype);
            void  *buf        = elem_size ? malloc((size_t)old_dims[0] * elem_size) : NULL;

            if (buf) {
                void *bufp = buf;

                if (H5VLdataset_read(1, &prev_ds, file_obj->under_vol_id, &dtype, &prev_space, &prev_space,
                                       H5P_DATASET_XFER_DEFAULT, &bufp, NULL) >= 0) {
                    /* The destination selection is a hyperslab of the NEW
                     * (larger) object's own dataspace, [0, old_dims[0]) --
                     * prev_space's extent is the OLD, smaller size and
                     * cannot be used as the destination file-space. */
                    hid_t   dst_space = H5Screate_simple(1, new_dims, NULL);
                    hsize_t start = 0;

                    if (dst_space >= 0 &&
                        H5Sselect_hyperslab(dst_space, H5S_SELECT_SET, &start, NULL, old_dims, NULL) >= 0) {
                        const void *cbufp = buf;

                        H5VLdataset_write(1, &replay_under[i], file_obj->under_vol_id, &dtype, &prev_space,
                                            &dst_space, H5P_DATASET_XFER_DEFAULT, &cbufp, NULL);
                    }
                    if (dst_space >= 0)
                        H5Sclose(dst_space);
                }
                free(buf);
            }
            H5Tclose(dtype);
        }
        H5Sclose(prev_space);
        H5VLdataset_close(prev_ds, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    }

    return 0;
} /* end H5VL__stream_carry_forward_resized() */

/*-------------------------------------------------------------------------
 * Links.
 *
 * A link created while a step is open -- a NeXus writer's
 * /entry/data/data -> /entry/instrument/detector/data -- used to go straight
 * to the live namespace, where the target does not exist (a dataset lives
 * only under /step/<k>/): a hard link failed and a soft link dangled. It is
 * now a Kind.Link entry of the step, its payload the link type ('h' or 's')
 * followed by the target's logical path. Replay makes the link in
 * /step/<n>/, naming the target as of that step, and the path index learns
 * the link's path, so a connector reader opening it resolves there. A later
 * step that writes the target gets the link again (H5VL__stream_fold_links()),
 * so every step's native view is complete and no link names a stale copy.
 * Best effort at replay: a link that cannot be made does not fail the step.
 *-------------------------------------------------------------------------
 */

/* name, relative to base unless it starts with '/', as a logical path. */
static char *
H5VL__stream_abs_path(const char *base, const char *name)
{
    if (!name)
        return NULL;
    if (name[0] == '/')
        return strdup(name);
    return H5VL__stream_child_path(base ? base : "", name);
} /* end H5VL__stream_abs_path() */

/* Append a Kind.Link entry for path -> target to the open step. */
static herr_t
H5VL__stream_pending_link(H5VL_stream_file_state_t *fs, const char *path, const char *target, char type)
{
    H5VL_stream_pending_entry_t e;
    size_t                      tlen = strlen(target);

    memset(&e, 0, sizeof(e));
    e.kind     = vs_Kind_Link;
    e.dcpl_id  = H5I_INVALID_HID;
    e.dapl_id  = H5I_INVALID_HID;
    /* no type or dataspace of its own; these keep the entry encodable */
    e.type_id  = H5Tcopy(H5T_NATIVE_UCHAR);
    e.space_id = H5Screate(H5S_SCALAR);
    e.path     = strdup(path);
    if (e.type_id < 0 || e.space_id < 0 || !e.path || NULL == (e.payload = (uint8_t *)malloc(tlen + 1))) {
        H5VL__stream_pending_entry_clear(&e);
        return -1;
    }
    e.payload[0] = (uint8_t)type;
    memcpy(e.payload + 1, target, tlen);
    e.payload_len = tlen + 1;
    if (H5VL__stream_pending_append(fs, &e) == (size_t)-1) {
        H5VL__stream_pending_entry_clear(&e);
        return -1;
    }
    return 0;
} /* end H5VL__stream_pending_link() */

/* Capture a hard or soft link created in the open step. Returns 1 if it
 * was captured, 0 if it should pass through, -1 on failure. */
static int
H5VL__stream_capture_link(H5VL_stream_t *o, const H5VL_link_create_args_t *args,
                          const H5VL_loc_params_t *loc_params)
{
    H5VL_stream_file_state_t *fs = o ? o->file_state : NULL;
    char                     *path = NULL, *target = NULL;
    char                      type;
    int                       ret = -1;

    if (!fs || fs->is_reader || fs->step_state != H5F_STEP_IN_STEP || !o->path ||
        loc_params->type != H5VL_OBJECT_BY_NAME ||
        (args->op_type != H5VL_LINK_CREATE_HARD && args->op_type != H5VL_LINK_CREATE_SOFT))
        return 0;
    if (NULL == (path = H5VL__stream_abs_path(o->path, loc_params->loc_data.loc_by_name.name)))
        return -1;

    if (args->op_type == H5VL_LINK_CREATE_HARD) {
        const H5VL_stream_t     *cur = (const H5VL_stream_t *)args->args.hard.curr_obj;
        const H5VL_loc_params_t *cl  = &args->args.hard.curr_loc_params;
        const char              *base = cur ? cur->path : o->path;

        type = 'h';
        if (!base || (cl->type != H5VL_OBJECT_BY_NAME && cl->type != H5VL_OBJECT_BY_SELF)) {
            free(path);
            return 0; /* a target named some other way: pass it through */
        }
        target = cl->type == H5VL_OBJECT_BY_SELF ? strdup(base)
                                                  : H5VL__stream_abs_path(base, cl->loc_data.loc_by_name.name);
    }
    else {
        const char *t = args->args.soft.target;
        char       *dir;
        char       *slash;

        type = 's';
        if (!t || NULL == (dir = strdup(path))) {
            free(path);
            return -1;
        }
        if ((slash = strrchr(dir, '/')))
            *slash = '\0';
        target = H5VL__stream_abs_path(dir, t);
        free(dir);
    }
    if (target && H5VL__stream_pending_link(fs, path, target, type) >= 0)
        ret = 1;
    free(path);
    free(target);
    return ret;
} /* end H5VL__stream_capture_link() */

/* Remember a replayed link, so later steps that write its target get it. */
static void
H5VL__stream_links_note(H5VL_stream_file_state_t *fs, const char *path, const char *target, char type)
{
    size_t k;

    for (k = 0; k < fs->n_links; k++)
        if (!strcmp(fs->links[k].path, path)) {
            char *t = strdup(target);

            if (t) {
                free(fs->links[k].target);
                fs->links[k].target = t;
                fs->links[k].type   = type;
            }
            return;
        }
    if (fs->n_links == fs->cap_links) {
        size_t              cap   = fs->cap_links ? fs->cap_links * 2 : 8;
        H5VL_stream_link_t *grown = (H5VL_stream_link_t *)realloc(fs->links, cap * sizeof(*grown));

        if (!grown)
            return;
        fs->links     = grown;
        fs->cap_links = cap;
    }
    fs->links[fs->n_links].path   = strdup(path);
    fs->links[fs->n_links].target = strdup(target);
    fs->links[fs->n_links].type   = type;
    if (fs->links[fs->n_links].path && fs->links[fs->n_links].target)
        fs->n_links++;
    else {
        free(fs->links[fs->n_links].path);
        free(fs->links[fs->n_links].target);
    }
} /* end H5VL__stream_links_note() */

/* Called by H5Fend_step() before it commits: a known link whose target this
 * step writes, and which the step does not link itself, is linked again. */
static void
H5VL__stream_fold_links(H5VL_stream_file_state_t *fs)
{
    size_t k, i;

    for (k = 0; k < fs->n_links; k++) {
        int writes_target = 0, links_itself = 0;

        for (i = 0; i < fs->n_pending; i++) {
            const H5VL_stream_pending_entry_t *pe = &fs->pending[i];

            if (!pe->path)
                continue;
            if (pe->kind == vs_Kind_DsetCreate && !strcmp(pe->path, fs->links[k].target))
                writes_target = 1;
            else if (pe->kind == vs_Kind_Link && !strcmp(pe->path, fs->links[k].path))
                links_itself = 1;
        }
        if (writes_target && !links_itself)
            (void)H5VL__stream_pending_link(fs, fs->links[k].path, fs->links[k].target, fs->links[k].type);
    }
} /* end H5VL__stream_fold_links() */

/* Replay one Kind.Link entry into /step/<n>/: the link, naming its target as
 * of this step -- the target's copy under /step/<r>/, or, for something the
 * stream does not carry (a group), its own path. Best effort. */
static void
H5VL__stream_replay_link(H5VL_stream_t *file_obj, const char *path, const uint8_t *payload, uint64_t plen,
                         const char *step_root, uint64_t physical_step)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;
    H5VL_link_create_args_t   largs;
    H5VL_loc_params_t         lloc;
    char                      full[1100], tphys[1200], *target;
    char                      type;
    uint64_t                  r;
    herr_t                    status;

    if (!path || !payload || plen < 2 || ((type = (char)payload[0]) != 'h' && type != 's') ||
        NULL == (target = (char *)malloc((size_t)plen)))
        return;
    memcpy(target, payload + 1, (size_t)plen - 1);
    target[plen - 1] = '\0';

    snprintf(full, sizeof(full), "%s%s", step_root, path);
    {
        const char *slash = strrchr(full, '/');

        if (slash && slash != full) {
            char  dir[1100];
            void *grp;

            snprintf(dir, sizeof(dir), "%.*s", (int)(slash - full), full);
            if ((grp = H5VL__stream_replay_ensure_group(file_obj->under_object, file_obj->under_vol_id, dir)))
                H5VLgroup_close(grp, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
        }
    }
    if (fs && H5VL__stream_path_index_resolve(fs, target, physical_step, &r) >= 0)
        snprintf(tphys, sizeof(tphys), "/step/%llu%s", (unsigned long long)r, target);
    else
        snprintf(tphys, sizeof(tphys), "%s", target);

    memset(&largs, 0, sizeof(largs));
    memset(&lloc, 0, sizeof(lloc));
    lloc.obj_type                     = H5I_FILE;
    lloc.type                         = H5VL_OBJECT_BY_NAME;
    lloc.loc_data.loc_by_name.name    = full;
    lloc.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;
    if (type == 'h') {
        largs.op_type                                           = H5VL_LINK_CREATE_HARD;
        largs.args.hard.curr_obj                                = file_obj->under_object;
        largs.args.hard.curr_loc_params.obj_type                = H5I_FILE;
        largs.args.hard.curr_loc_params.type                    = H5VL_OBJECT_BY_NAME;
        largs.args.hard.curr_loc_params.loc_data.loc_by_name.name    = tphys;
        largs.args.hard.curr_loc_params.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;
    }
    else {
        largs.op_type          = H5VL_LINK_CREATE_SOFT;
        largs.args.soft.target = tphys;
    }
    H5E_BEGIN_TRY
    {
        status = H5VLlink_create(&largs, file_obj->under_object, &lloc, file_obj->under_vol_id,
                                 H5P_LINK_CREATE_DEFAULT, H5P_LINK_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
    }
    H5E_END_TRY
    if (status >= 0 && fs && !fs->is_reader)
        H5VL__stream_links_note(fs, path, target, type);
    free(target);
} /* end H5VL__stream_replay_link() */

/* An attribute replayed onto a dataset this step did not write: step n has
 * no copy of the dataset to hold it. Alias the dataset's last written copy,
 * /step/<r><parent_path>, at full_parent as a virtual dataset mapping all of
 * it, so a native reader of step n finds a dataset there -- with that
 * copy's data, and this step's attribute -- rather than a group of its
 * name. Returns the alias, or NULL if parent_path was not a dataset written
 * in an earlier step (a group: the caller makes one). */
static void *
H5VL__stream_replay_alias_dataset(H5VL_stream_t *file_obj, const char *parent_path, const char *full_parent,
                                  uint64_t physical_step)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;
    H5VL_loc_params_t         loc;
    H5VL_dataset_get_args_t   g;
    char                      name[1100], src[1200];
    hsize_t                   dims[H5S_MAX_RANK];
    hid_t                     type = H5I_INVALID_HID, space = H5I_INVALID_HID, vspace = H5I_INVALID_HID;
    hid_t                     dcpl = H5I_INVALID_HID;
    void                     *prev, *alias = NULL;
    uint64_t                  r;
    int                       rank;

    if (!fs || physical_step == 0 || H5VL__stream_path_index_resolve(fs, parent_path, physical_step - 1, &r) < 0)
        return NULL;

    memset(&loc, 0, sizeof(loc));
    loc.obj_type = H5I_FILE;
    loc.type     = H5VL_OBJECT_BY_SELF;
    snprintf(name, sizeof(name), "/step/%llu%s", (unsigned long long)r, parent_path);
    if (NULL == (prev = H5VLdataset_open(file_obj->under_object, &loc, file_obj->under_vol_id, name,
                                         H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL)))
        return NULL;
    g.op_type = H5VL_DATASET_GET_TYPE;
    if (H5VLdataset_get(prev, file_obj->under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
        goto done;
    type      = g.args.get_type.type_id;
    g.op_type = H5VL_DATASET_GET_SPACE;
    if (H5VLdataset_get(prev, file_obj->under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
        goto done;
    space = g.args.get_space.space_id;
    if ((rank = H5Sget_simple_extent_dims(space, dims, NULL)) < 0 ||
        (vspace = rank == 0 ? H5Screate(H5S_SCALAR) : H5Screate_simple(rank, dims, NULL)) < 0 ||
        H5Sselect_all(space) < 0)
        goto done;
    {
        size_t o = (size_t)snprintf(src, sizeof(src), "/step/%llu", (unsigned long long)r);

        H5VL__stream_vds_escape(src + o, sizeof(src) - o, parent_path);
    }
    if ((dcpl = H5Pcreate(H5P_DATASET_CREATE)) < 0 || H5Pset_virtual(dcpl, vspace, ".", src, space) < 0)
        goto done;
    {
        /* its parent group under /step/<n>/, which this step may not have */
        const char *slash = strrchr(full_parent, '/');

        if (slash && slash != full_parent) {
            void *grp;

            snprintf(name, sizeof(name), "%.*s", (int)(slash - full_parent), full_parent);
            if (NULL == (grp = H5VL__stream_replay_ensure_group(file_obj->under_object, file_obj->under_vol_id,
                                                                name)))
                goto done;
            H5VLgroup_close(grp, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
        }
    }
    alias = H5VLdataset_create(file_obj->under_object, &loc, file_obj->under_vol_id, full_parent,
                               H5P_LINK_CREATE_DEFAULT, type, vspace, dcpl, H5P_DATASET_ACCESS_DEFAULT,
                               H5P_DATASET_XFER_DEFAULT, NULL);

done:
    H5VLdataset_close(prev, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    if (dcpl >= 0)
        H5Pclose(dcpl);
    if (vspace >= 0)
        H5Sclose(vspace);
    if (space >= 0)
        H5Sclose(space);
    if (type >= 0)
        H5Tclose(type);
    return alias;
} /* end H5VL__stream_replay_alias_dataset() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_replay_manifest
 *
 * Purpose:     The M2 core (M7: the second half of what was
 *              H5VL__stream_replay_step(), now reusable). Decodes
 *              manifest_buf and replays it -- creating real objects
 *              group-based under /step/<physical_step>/ (physical_step read
 *              from the *decoded* manifest, not passed in, so this always
 *              targets exactly the step the manifest itself claims) from
 *              the decoded ids, never any live ones. That decode round trip
 *              is the point: it is what proves the manifest -- not just the
 *              connector's own bookkeeping -- faithfully reproduces HDF5's
 *              data model (types, selections, chunking/filters).
 *
 *              Entries replay in original capture order. A DsetWrite or Attr
 *              entry always has a DsetCreate entry earlier in the same pass:
 *              a placeholder (the only source of either) can only be created
 *              by dataset_create()/attr_create() while IN_STEP. Replay finds
 *              it by scanning already-replayed entries for a matching path
 *              rather than needing a separate index.
 *
 *              pending_for_wiring/n_pending_for_wiring wire a DsetCreate/Attr
 *              entry's replayed object into the application's still-open
 *              placeholder handle (see H5VL_stream_dataset_close()), index-
 *              for-index with the manifest's own entries -- only valid when
 *              this manifest was JUST built from that exact pending buffer
 *              (the normal, same-step case: pass fs->pending/fs->n_pending).
 *              Pass NULL/0 when replaying a manifest recovered from
 *              elsewhere (M7's spill drain, H5VL__stream_drain_spill()) --
 *              every replayed object is then closed immediately instead,
 *              which M7's H5VL__stream_apply_queue_policy() guarantees is
 *              correct by never spilling or discarding a step that has an
 *              open placeholder in the first place (see its comment).
 *
 *              M6: this function is unchanged for a parallel (has_comm)
 *              writer -- it is simply called once per rank, each replaying
 *              its own pending[] against the same collectively-opened
 *              underlying file. That is sufficient, not a shortcut,
 *              *given* this milestone's scope decision: every rank
 *              creates the same set of objects (the ordinary parallel-HDF5
 *              pattern of all ranks calling H5Dcreate2()/H5Acreate2() etc.
 *              with matching arguments), varying only in which hyperslab
 *              each rank's own DsetWrite entries cover. Under that
 *              assumption, N ranks independently replaying identical
 *              create-entries against a shared file *is* the correct,
 *              standard parallel-HDF5 collective-create pattern -- HDF5
 *              itself coordinates it into one shared object, not this
 *              connector. Each rank's writes are independent (no DXPL
 *              collective I/O requested), which is safe because writer
 *              ranks' hyperslabs do not overlap. Heterogeneous per-rank
 *              object sets -- rank 0 creating a dataset rank 1 never
 *              touches -- are out of scope for this increment; that needs
 *              real cross-rank manifest aggregation (H5Sselect_project_
 *              intersection, per dev-plan.md's M6 section) and is where
 *              the Subfiling-style I/O-concentrator topology belongs.
 *              See H5VL_stream_file_optional()'s begin_step/end_step
 *              handling for the collective barriers around this call.
 *
 * Return:      Success:    0
 *              Failure:    -1 (the caller discards the pending buffer either
 *                          way -- a partial replay is not salvaged)
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_replay_manifest(H5VL_stream_t *file_obj, const uint8_t *manifest_buf, size_t manifest_len,
                               const uint8_t *payload_buf, H5VL_stream_pending_entry_t *pending_for_wiring,
                               size_t n_pending_for_wiring)
{
    H5VL_stream_file_state_t *fs           = file_obj->file_state;
    void                     **replay_under = NULL;
    uint8_t                  *needs_close  = NULL;
    char                      *step_root    = NULL;
    size_t                     payload_len  = 0;
    uint64_t                   physical_step = 0;
    size_t                     i, k;
    herr_t                     ret_value = 0;

    /* Pass 2: decode the manifest and replay it entry by entry, using only
     * the decoded ids -- see the function comment above. */
    {
        vs_Step_table_t step      = vs_Step_as_root(manifest_buf);
        vs_Entry_vec_t  entries   = step ? vs_Step_entries(step) : NULL;
        size_t          n_entries = entries ? vs_Entry_vec_len(entries) : 0;

        if (!step || (pending_for_wiring && n_entries != n_pending_for_wiring)) {
            ret_value = -1;
            goto done;
        }

        /* dev-plan.md's residual risks: H5Tdecode2()/H5Sdecode() below lean
         * on HDF5's own encoding compatibility, which is not guaranteed
         * across a minor version bump (H5Sencode2() itself widened to
         * 64-bit selections between 1.10 and 1.12 -- the precedent this
         * schema's hdf5_version field exists to catch). Compare at
         * major.minor granularity, ignoring the release/patch digits
         * (HDF5's versioning policy never changes on-disk/encoding format
         * in a patch release): a mismatch here is refused with a clear
         * diagnostic before either decode call runs, rather than risking
         * whatever H5Tdecode2()/H5Sdecode() do with bytes from an
         * incompatible encoder. written_ver encodes maj*1e6 + minor*1e3 +
         * release, the same packing H5VL__stream_build_manifest() (and its
         * M6.5/M7 siblings) used to write it. */
        {
            uint32_t written_ver = vs_Step_hdf5_version(step);
            unsigned  cur_maj, cur_minor, cur_rel;

            H5get_libversion(&cur_maj, &cur_minor, &cur_rel);

            if (written_ver / 1000u != ((uint32_t)cur_maj * 1000u + (uint32_t)cur_minor)) {
                char msg[256];

                /* Reported through the error stack rather than stderr. A
                 * library writing to the application's stderr is bad enough
                 * on its own; in an MPI job it multiplies by rank count, and
                 * it is invisible to a caller that inspects H5Eprint(). */
                snprintf(msg, sizeof(msg),
                         "manifest was written by HDF5 %u.%u.x but this process is running HDF5 %u.%u.%u "
                         "-- refusing to decode, since H5Tdecode2()/H5Sdecode() compatibility is not "
                         "guaranteed across a minor version change",
                         written_ver / 1000000u, (written_ver / 1000u) % 1000u, cur_maj, cur_minor,
                         cur_rel);
                H5VL_STREAM_ERR(H5VL_stream_err_manifest_g, msg);
                ret_value = -1;
                goto done;
            }
        }

        /* Schema-recorded, not recomputed from entries: build_manifest()
         * writes it once as the authoritative total (dev-plan.md's Step
         * manifest section), and this is exactly the value the persistence
         * block below needs for the .payload dataspace. */
        payload_len   = (size_t)vs_Step_payload_bytes(step);
        physical_step = vs_Step_physical_step(step);

        if (NULL == (step_root = (char *)malloc(32))) { /* "/step/" + up to 20 digits + '\0' */
            ret_value = -1;
            goto done;
        }
        snprintf(step_root, 32, "/step/%llu", (unsigned long long)physical_step);

        if (n_entries > 0) {
            if (NULL == (replay_under = (void **)calloc(n_entries, sizeof(void *))) ||
                NULL == (needs_close = (uint8_t *)calloc(n_entries, sizeof(uint8_t)))) {
                ret_value = -1;
                goto done;
            }
        }

        /* Two passes over the same entries: every non-attribute entry, then
         * every attribute, each in manifest order. An attribute is attached
         * to an object by path, and when it is written before its dataset in
         * the same step (H5Awrite() then H5Dwrite() on handles kept open),
         * its entry comes first -- replaying it in order made a group of the
         * dataset's name, and the dataset's own create then failed on the
         * clash, losing the step. No entry kind removes or renames an
         * object, so moving attributes last cannot strand one. */
        for (k = 0; k < 2 * n_entries; k++)
            if (i = k % n_entries,
                (vs_Entry_kind(vs_Entry_vec_at(entries, i)) == vs_Kind_Attr ||
                 vs_Entry_kind(vs_Entry_vec_at(entries, i)) == vs_Kind_Link) == (k >= n_entries)) {
            vs_Entry_table_t        e     = vs_Entry_vec_at(entries, i);
            vs_Kind_enum_t           kind  = vs_Entry_kind(e);
            const char              *path  = vs_Entry_path(e);
            flatbuffers_uint8_vec_t  type_enc  = vs_Entry_type_enc(e);
            flatbuffers_uint8_vec_t  space_enc = vs_Entry_space_enc(e);
            flatbuffers_uint8_vec_t  dcpl_enc  = vs_Entry_dcpl_enc(e);
            uint64_t                 poff  = vs_Entry_payload_off(e);
            uint64_t                 plen  = vs_Entry_payload_len(e);
            hid_t                    dtype = -1, dspace = -1, ddcpl = -1;
            const uint8_t           *type_enc_ptr = type_enc;
            size_t                   type_enc_actual_len = flatbuffers_uint8_vec_len(type_enc);

            /* Where this entry's bytes live. Normally the concatenated
             * payload buffer at poff -- but H5VL__stream_build_manifest() is
             * allowed to skip building that when nothing will read it (see
             * H5VL__stream_replay_step()), in which case the bytes are still
             * right there in the pending entry this manifest was just built
             * from. Same bytes either way; one fewer full-size copy. */
            const uint8_t *entry_payload = NULL;

            if (payload_buf)
                entry_payload = payload_buf + poff;
            else if (pending_for_wiring && i < n_pending_for_wiring)
                entry_payload = pending_for_wiring[i].payload;

            /* Every payload slice must lie inside the payload buffer the
             * step declares. The manifest's own payload_bytes total is what
             * sizes that buffer, so an entry naming a range beyond it reads
             * past the end. Cannot happen for a manifest this process just
             * built, but this same function also replays manifests recovered
             * from BAKE (H5VL__stream_drain_spill()), and "do not trust
             * blindly" is the rule that path already follows for its own
             * length header. */
            if (plen > 0 && payload_buf && (poff > payload_len || plen > payload_len - poff)) {
                ret_value = -1;
                goto done;
            }
            /* An entry with payload but no reachable bytes at all is a
             * programming error here, not a malformed manifest: it means a
             * caller asked for the concatenated buffer to be skipped without
             * supplying the pending entries to read instead. */
            if (plen > 0 && !entry_payload) {
                ret_value = -1;
                goto done;
            }

            /* H5VL__stream_type_cache_lookup()'s comment: a DsetWrite entry
             * with an empty type_enc means the writer omitted it because it
             * was identical to the last one sent for this path -- resolve
             * it from this process's own mirror of that same cache instead
             * (this always runs in the same process, immediately after
             * H5VL__stream_build_manifest() built the buffer being decoded
             * here -- see this function's own comment on why "reader" does
             * not mean a separate process for this call). */
            if (kind == vs_Kind_DsetWrite && type_enc_actual_len == 0) {
                type_enc_ptr = H5VL__stream_type_cache_lookup(fs->replay_type_cache, &fs->replay_type_map,
                                                                path, &type_enc_actual_len);
                if (!type_enc_ptr) {
                    ret_value = -1;
                    goto done;
                }
            }

            /* Record where this object physically landed, the same way
             * H5VL__stream_reader_index_one_step() does for a reader. A
             * writer needs the identical logical -> "/step/<k>/..." mapping
             * to resolve an H5R reference target: the application names
             * "/target", but the object only ever exists at
             * "/step/<k>/target", and only from the step that created it
             * onward. See H5VL__stream_resolve_physical_path(). */
            if ((kind == vs_Kind_DsetCreate || kind == vs_Kind_Attr || kind == vs_Kind_Link) && path &&
                H5VL__stream_path_index_add(fs, path, physical_step) < 0) {
                ret_value = -1;
                goto done;
            }
            if (kind == vs_Kind_Link && path)
                H5VL__stream_path_index_mark_link(fs, path);

            if ((dtype = H5Tdecode2(type_enc_ptr, type_enc_actual_len)) < 0 ||
                (dspace = H5Sdecode(space_enc)) < 0) {
                if (dtype >= 0)
                    H5Tclose(dtype);
                ret_value = -1;
                goto done;
            }

            if (kind == vs_Kind_DsetWrite && flatbuffers_uint8_vec_len(type_enc) > 0 &&
                H5VL__stream_type_cache_upsert(&fs->replay_type_cache, &fs->n_replay_type_cache,
                                                 &fs->cap_replay_type_cache, &fs->replay_type_map, path,
                                                 type_enc, flatbuffers_uint8_vec_len(type_enc)) < 0) {
                H5Tclose(dtype);
                H5Sclose(dspace);
                ret_value = -1;
                goto done;
            }
            if ((kind == vs_Kind_DsetCreate || kind == vs_Kind_Attr) && dcpl_enc &&
                flatbuffers_uint8_vec_len(dcpl_enc) > 0) {
                if ((ddcpl = H5Pdecode(dcpl_enc)) < 0) {
                    H5Tclose(dtype);
                    H5Sclose(dspace);
                    ret_value = -1;
                    goto done;
                }
            }

            if (kind == vs_Kind_DsetCreate) {
                char              *full_path;
                size_t             full_len = strlen(step_root) + strlen(path) + 1;
                H5VL_loc_params_t  loc_params;
                void              *real;

                if (NULL == (full_path = (char *)malloc(full_len))) {
                    H5Tclose(dtype);
                    H5Sclose(dspace);
                    if (ddcpl >= 0)
                        H5Pclose(ddcpl);
                    ret_value = -1;
                    goto done;
                }
                snprintf(full_path, full_len, "%s%s", step_root, path);

                memset(&loc_params, 0, sizeof(loc_params));
                loc_params.obj_type = H5I_FILE;
                loc_params.type     = H5VL_OBJECT_BY_SELF;

                {
                    char *last_slash = strrchr(full_path, '/');
                    void *parent;

                    *last_slash = '\0'; /* split into ancestor path + leaf name */

                    parent = H5VL__stream_replay_ensure_group(file_obj->under_object, file_obj->under_vol_id,
                                                               full_path);
                    *last_slash = '/';

                    if (!parent) {
                        free(full_path);
                        H5Tclose(dtype);
                        H5Sclose(dspace);
                        if (ddcpl >= 0)
                            H5Pclose(ddcpl);
                        ret_value = -1;
                        goto done;
                    }

                    loc_params.obj_type = H5I_GROUP;

                    real = H5VLdataset_create(parent, &loc_params, file_obj->under_vol_id, last_slash + 1,
                                              H5P_LINK_CREATE_DEFAULT, dtype, dspace,
                                              ddcpl >= 0 ? ddcpl : H5P_DATASET_CREATE_DEFAULT,
                                              H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
                    H5VLgroup_close(parent, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                }
                free(full_path);

                if (!real) {
                    H5Tclose(dtype);
                    H5Sclose(dspace);
                    if (ddcpl >= 0)
                        H5Pclose(ddcpl);
                    ret_value = -1;
                    goto done;
                }

                replay_under[i] = real;

                if (pending_for_wiring && pending_for_wiring[i].owner_wrapper) {
                    pending_for_wiring[i].owner_wrapper->under_object = real;
                    pending_for_wiring[i].owner_wrapper->obj_state    = H5VL_STREAM_OBJ_LIVE;
                }
                else
                    needs_close[i] = 1;
            }
            else if (kind == vs_Kind_DsetWrite) {
                void                   *real = NULL;
                size_t                  j;
                hid_t                   mem_space = -1;
                hssize_t                n_elem;
                flatbuffers_uint8_vec_t create_dcpl_enc     = NULL;
                size_t                  create_dcpl_enc_len = 0;

                /* Also picks up the creating entry's own dcpl_enc: a
                 * DsetWrite entry carries no DCPL of its own (see
                 * H5VL_stream_pending_entry_t), so the pipeline this data
                 * actually landed under -- what M8.5.1's zero-copy fast path
                 * has to compare a subscriber's request against -- is only
                 * available from the DsetCreate being resolved here. */
                for (j = i; j-- > 0;)
                    if (vs_Entry_kind(vs_Entry_vec_at(entries, j)) == vs_Kind_DsetCreate &&
                        strcmp(vs_Entry_path(vs_Entry_vec_at(entries, j)), path) == 0) {
                        vs_Entry_table_t ce = vs_Entry_vec_at(entries, j);

                        real                = replay_under[j];
                        create_dcpl_enc     = vs_Entry_dcpl_enc(ce);
                        create_dcpl_enc_len = flatbuffers_uint8_vec_len(create_dcpl_enc);
                        break;
                    }

                if (!real || (n_elem = H5Sget_select_npoints(dspace)) < 0) {
                    H5Tclose(dtype);
                    H5Sclose(dspace);
                    ret_value = -1;
                    goto done;
                }

                {
                    hsize_t n_elem_h = (hsize_t)n_elem;

                    if ((mem_space = H5Screate_simple(1, &n_elem_h, NULL)) < 0) {
                        H5Tclose(dtype);
                        H5Sclose(dspace);
                        ret_value = -1;
                        goto done;
                    }
                }

                {
                    const void *payload_ptr = entry_payload;
                    int         vl_kind     = H5VL__stream_type_vl_kind(dtype);
                    void       *vl_buf      = NULL;
                    herr_t      w;

                    /* A VL entry's payload is the deep-serialized form (see
                     * H5VL__stream_vl_serialize()), not writable elements --
                     * rebuild real hvl_t/char* values pointing at fresh
                     * allocations before handing it to the under connector. */
                    if (vl_kind != H5VL_STREAM_VL_NONE) {
                        if (H5VL__stream_vl_deserialize(entry_payload, (size_t)plen, (size_t)n_elem,
                                                        dtype, vl_kind, &vl_buf) < 0) {
                            H5Sclose(mem_space);
                            H5Tclose(dtype);
                            H5Sclose(dspace);
                            ret_value = -1;
                            goto done;
                        }
                        payload_ptr = vl_buf;
                    }

                    w = H5VLdataset_write(1, &real, file_obj->under_vol_id, &dtype, &mem_space, &dspace,
                                          H5P_DATASET_XFER_DEFAULT, &payload_ptr, NULL);

                    /* The write has copied whatever it needed, so these
                     * allocations are this connector's to release now. */
                    if (vl_buf)
                        H5VL__stream_vl_free(vl_buf, (size_t)n_elem, vl_kind);

                    H5Sclose(mem_space);
                    if (w < 0) {
                        H5Tclose(dtype);
                        H5Sclose(dspace);
                        ret_value = -1;
                        goto done;
                    }

#ifdef VOL_STREAM_HAVE_MERCURY
                    /* M8/M8.5: push the subset of this entry's bytes that
                     * overlaps each current subscriber's own requested
                     * range (see tr_mercury.c's header comment) -- 1-D
                     * element bounds of THIS write's own file-space
                     * selection, matching H5Fsubscribe()'s own
                     * H5Sget_select_bounds() use. vs_tr_writer_push_data()
                     * is itself a no-op when there is no transport or no
                     * subscriber overlapping this range, so this costs
                     * nothing on the ordinary M0-M7 path. Best-effort, same
                     * as vs_tr_writer_broadcast_step_ready(): a failed push
                     * must not fail the replay that already durably
                     * committed this data to the real file.
                     *
                     * A variable-length type takes the branch after this one:
                     * its in-memory form is hvl_t/char* pointers, meaningless
                     * in another process, so it is pushed in its serialized
                     * form instead. */
                    if (vl_kind == H5VL_STREAM_VL_NONE && file_obj->file_state &&
                        file_obj->file_state->transport) {
                        uint64_t w_start, w_count;

                        if (H5VL__stream_space_1d_bounds(dspace, &w_start, &w_count) >= 0) {
                            uint8_t *push_type_enc     = NULL;
                            size_t   push_type_enc_len = 0;
                            uint8_t *push_space_enc     = NULL;
                            size_t   push_space_enc_len = 0;
                            uint8_t *native_dcpl_enc     = NULL;
                            size_t   native_dcpl_enc_len = 0;

                            H5VL_stream_native_chunk_ctx_t native_ctx;

                            /* Only needed if a subscriber actually wants
                             * precision re-filtering (vs_tr_writer_push_
                             * data() hands this to the registered callback,
                             * see vs_tr_refilter_fn's comment) -- encoded
                             * unconditionally here since whether any
                             * subscriber wants it is tr_mercury.c's own
                             * per-subscriber decision, not something this
                             * call site can know in advance. */
                            H5VL__stream_encode_type(dtype, &push_type_enc, &push_type_enc_len);

                            /* M8.5 follow-up: the write's own dataspace, so
                             * the selection callback can confirm a
                             * subscriber's encoded selection describes the
                             * same extent before its flat indices are
                             * trusted -- see H5VL__stream_selection_runs().
                             * Best-effort like push_type_enc above: a failed
                             * encode just leaves routing on the bounding
                             * span. */
                            H5VL__stream_encode_space(dspace, &push_space_enc, &push_space_enc_len);

                            /* M8.5.1: offer the chunk-level zero-copy fast
                             * path what it needs -- the DCPL this write
                             * actually landed under, and a borrowed handle on
                             * the real dataset holding the already-filtered
                             * bytes. Only worth building when the write was
                             * chunked and filtered; an unfiltered or
                             * contiguous dataset has no stored compressed
                             * chunk to serve, so the fast path could not
                             * apply anyway. Everything here is strictly
                             * optional: on any failure the push simply goes
                             * out with NULLs and the callback takes its
                             * ordinary temporary-dataset route. */
                            memset(&native_ctx, 0, sizeof(native_ctx));
                            if (create_dcpl_enc && create_dcpl_enc_len > 0) {
                                hid_t nat = H5Pdecode(create_dcpl_enc);

                                if (nat >= 0) {
                                    if (H5Pget_layout(nat) == H5D_CHUNKED && H5Pget_nfilters(nat) > 0) {
                                        /* The manifest's own bytes are already
                                         * exactly what the callback needs to
                                         * compare against -- no re-encode. */
                                        native_dcpl_enc     = (uint8_t *)create_dcpl_enc;
                                        native_dcpl_enc_len = create_dcpl_enc_len;

                                        /* write_start/total_elems are filled
                                         * in per run at the push below. */
                                        native_ctx.under_dset   = real;
                                        native_ctx.under_vol_id = file_obj->under_vol_id;
                                    }
                                    H5Pclose(nat);
                                }
                            }

                            /* One push per contiguous flat run. A whole-
                             * dataset or leading-dimension-slab write is a
                             * single run, so the common case is unchanged;
                             * a strided write (a column, say) becomes
                             * several pushes, each truthfully describing
                             * where its own bytes belong. See
                             * H5VL__stream_space_flat_runs() for why one
                             * push cannot describe a strided write at all.
                             *
                             * If the selection cannot be decomposed (point
                             * or irregular selections, or more runs than
                             * the cap), nothing is pushed rather than
                             * something mislabelled -- the data is still
                             * durably in the file either way, and a
                             * subscriber missing a push is recoverable
                             * where silently wrong values are not. */
                            {
                                H5VL_stream_flat_run_t runs[H5VL_STREAM_MAX_PUSH_RUNS];
                                int                    n_runs;
                                uint64_t               buf_elem = 0;
                                size_t                 esize    = H5Tget_size(dtype);
                                int                    r;

                                n_runs = H5VL__stream_space_flat_runs(dspace, runs,
                                                                      H5VL_STREAM_MAX_PUSH_RUNS);
                                for (r = 0; r < n_runs; r++) {
                                    const void *run_ptr =
                                        (const uint8_t *)payload_ptr + (size_t)buf_elem * esize;

                                    /* Describe the zero-copy context in terms
                                     * of THIS run, not the whole write: the
                                     * fast path serves the dataset's stored
                                     * chunk, which is only the right answer
                                     * when the run being pushed is the whole
                                     * dataset. A multi-run (strided) write
                                     * therefore declines it per run rather
                                     * than by accident. */
                                    native_ctx.write_start = runs[r].start;
                                    native_ctx.total_elems = runs[r].count;

                                    vs_tr_writer_push_data(file_obj->file_state->transport, physical_step,
                                                             path, run_ptr, esize, runs[r].start,
                                                             runs[r].count, push_type_enc,
                                                             (uint64_t)push_type_enc_len, native_dcpl_enc,
                                                             (uint64_t)native_dcpl_enc_len,
                                                             native_ctx.under_dset ? &native_ctx : NULL,
                                                             push_space_enc,
                                                             (uint64_t)push_space_enc_len);
                                    buf_elem += runs[r].count;
                                }
                                (void)w_count;
                            }

                            /* native_dcpl_enc is deliberately not freed: it
                             * points into the manifest buffer, not to an
                             * allocation of this call's own. Nothing in
                             * native_ctx is owned here either. */
                            free(push_type_enc);
                            free(push_space_enc);
                        }
                    }
                    else if (vl_kind != H5VL_STREAM_VL_NONE && plen > 0 && file_obj->file_state &&
                             file_obj->file_state->transport) {
                        /* The captured payload is already the serialized
                         * form ([u64 tag][bytes] per selected element, in
                         * selection order), which the subscriber decodes.
                         * Only for a write whose selection is one run in
                         * flat order, where the elements' order is the
                         * range's own; otherwise it is not pushed. */
                        H5VL_stream_flat_run_t run;

                        if (H5VL__stream_space_flat_runs(dspace, &run, 1) == 1) {
                            uint8_t *push_type_enc      = NULL, *push_space_enc = NULL;
                            size_t   push_type_enc_len  = 0, push_space_enc_len = 0;

                            H5VL__stream_encode_type(dtype, &push_type_enc, &push_type_enc_len);
                            H5VL__stream_encode_space(dspace, &push_space_enc, &push_space_enc_len);
                            vs_tr_writer_push_opaque(file_obj->file_state->transport, physical_step, path,
                                                     entry_payload, (uint64_t)plen, run.start, run.count,
                                                     push_type_enc, (uint64_t)push_type_enc_len,
                                                     push_space_enc, (uint64_t)push_space_enc_len,
                                                     VS_TR_DELIVERY_VL_SERIALIZED);
                            free(push_type_enc);
                            free(push_space_enc);
                        }
                    }
#endif
                    (void)plen;
                }
            }
            else if (kind == vs_Kind_Attr) {
                const char        *at = strrchr(path, '@');
                char              *parent_path;
                char              *full_parent;
                H5VL_loc_params_t  loc_params;
                void              *attr;

                if (!at) {
                    H5Tclose(dtype);
                    H5Sclose(dspace);
                    if (ddcpl >= 0)
                        H5Pclose(ddcpl);
                    ret_value = -1;
                    goto done;
                }

                if (NULL == (parent_path = (char *)malloc((size_t)(at - path) + 1))) {
                    H5Tclose(dtype);
                    H5Sclose(dspace);
                    if (ddcpl >= 0)
                        H5Pclose(ddcpl);
                    ret_value = -1;
                    goto done;
                }
                memcpy(parent_path, path, (size_t)(at - path));
                parent_path[at - path] = '\0';

                {
                    size_t full_parent_len = strlen(step_root) + strlen(parent_path) + 1;

                    if (NULL == (full_parent = (char *)malloc(full_parent_len))) {
                        free(parent_path);
                        H5Tclose(dtype);
                        H5Sclose(dspace);
                        if (ddcpl >= 0)
                            H5Pclose(ddcpl);
                        ret_value = -1;
                        goto done;
                    }
                    snprintf(full_parent, full_parent_len, "%s%s", step_root, parent_path);
                }

                memset(&loc_params, 0, sizeof(loc_params));
                loc_params.obj_type                     = H5I_FILE;
                loc_params.type                         = H5VL_OBJECT_BY_NAME;
                loc_params.loc_data.loc_by_name.name    = full_parent;
                loc_params.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;

                /* The first attempt is a routine probe whenever the parent
                 * hasn't been created by an earlier entry this pass (e.g. an
                 * attribute directly on the file root, or on a plain group)
                 * -- suppress it the same way
                 * H5VL__stream_replay_ensure_group() does. If it fails,
                 * materialize the parent group and retry for real, with
                 * normal error visibility. */
                {
                    H5E_auto2_t old_func;
                    void       *old_data;
                    hid_t       err_id;

                    H5Eget_auto2(H5E_DEFAULT, &old_func, &old_data);
                    H5Eset_auto2(H5E_DEFAULT, NULL, NULL);
                    err_id = H5Eget_current_stack();

                    attr = H5VLattr_create(file_obj->under_object, &loc_params, file_obj->under_vol_id, at + 1,
                                           dtype, dspace, ddcpl >= 0 ? ddcpl : H5P_ATTRIBUTE_CREATE_DEFAULT,
                                           H5P_ATTRIBUTE_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);

                    H5Eset_current_stack(err_id);
                    H5Eset_auto2(H5E_DEFAULT, old_func, old_data);
                }

                if (!attr) {
                    /* A dataset this step did not write: alias its last copy
                     * rather than make a group of its name. */
                    void *alias =
                        H5VL__stream_replay_alias_dataset(file_obj, parent_path, full_parent, physical_step);

                    if (alias) {
                        attr = H5VLattr_create(file_obj->under_object, &loc_params, file_obj->under_vol_id,
                                               at + 1, dtype, dspace,
                                               ddcpl >= 0 ? ddcpl : H5P_ATTRIBUTE_CREATE_DEFAULT,
                                               H5P_ATTRIBUTE_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
                        H5VLdataset_close(alias, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                    }
                }
                if (!attr) {
                    void *grp = H5VL__stream_replay_ensure_group(file_obj->under_object,
                                                                   file_obj->under_vol_id, full_parent);
                    if (grp) {
                        attr = H5VLattr_create(file_obj->under_object, &loc_params, file_obj->under_vol_id,
                                               at + 1, dtype, dspace,
                                               ddcpl >= 0 ? ddcpl : H5P_ATTRIBUTE_CREATE_DEFAULT,
                                               H5P_ATTRIBUTE_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
                        H5VLgroup_close(grp, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                    }
                }
                free(parent_path);
                free(full_parent);

                if (!attr) {
                    H5Tclose(dtype);
                    H5Sclose(dspace);
                    if (ddcpl >= 0)
                        H5Pclose(ddcpl);
                    ret_value = -1;
                    goto done;
                }

                if (plen > 0) {
                    const void *payload_ptr = entry_payload;
                    int         vl_kind     = H5VL__stream_type_vl_kind(dtype);
                    void       *vl_buf      = NULL;
                    hssize_t    a_nelem     = H5Sget_select_npoints(dspace);
                    herr_t      aw;

                    /* Same as the DsetWrite path: a VL entry's payload is the
                     * deep-serialized form, not writable elements. */
                    if (vl_kind != H5VL_STREAM_VL_NONE && a_nelem > 0) {
                        if (H5VL__stream_vl_deserialize(entry_payload, (size_t)plen, (size_t)a_nelem,
                                                        dtype, vl_kind, &vl_buf) < 0) {
                            H5VLattr_close(attr, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                            H5Tclose(dtype);
                            H5Sclose(dspace);
                            if (ddcpl >= 0)
                                H5Pclose(ddcpl);
                            ret_value = -1;
                            goto done;
                        }
                        payload_ptr = vl_buf;
                    }

                    aw = H5VLattr_write(attr, file_obj->under_vol_id, dtype, payload_ptr,
                                        H5P_DATASET_XFER_DEFAULT, NULL);

                    if (vl_buf)
                        H5VL__stream_vl_free(vl_buf, (size_t)a_nelem, vl_kind);

                    if (aw < 0) {
                        H5VLattr_close(attr, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                        H5Tclose(dtype);
                        H5Sclose(dspace);
                        if (ddcpl >= 0)
                            H5Pclose(ddcpl);
                        ret_value = -1;
                        goto done;
                    }

#ifdef VOL_STREAM_HAVE_MERCURY
                    /* M8.5: same push as a DsetWrite entry gets, for the same
                     * reason -- a subscription to an attribute path
                     * previously validated fine but silently never received
                     * anything. path is the "@"-joined internal form
                     * H5VL__stream_attr_path() builds (e.g. "/group@name"),
                     * so a subscriber wanting attribute data must subscribe
                     * using that same form -- not documented as public API
                     * yet, since M8/M8.5 never claimed attribute
                     * subscriptions as in scope; this closes the silent gap
                     * without promising more than that. */
                    /* Not a variable-length attribute, for the reason the
                     * dataset push above gives. */
                    if (vl_kind == H5VL_STREAM_VL_NONE && file_obj->file_state &&
                        file_obj->file_state->transport) {
                        uint64_t a_start, a_count;

                        if (H5VL__stream_space_1d_bounds(dspace, &a_start, &a_count) >= 0) {
                            uint8_t *push_type_enc      = NULL;
                            size_t   push_type_enc_len  = 0;
                            uint8_t *push_space_enc     = NULL;
                            size_t   push_space_enc_len = 0;

                            H5VL__stream_encode_type(dtype, &push_type_enc, &push_type_enc_len);

                            /* M8.5 follow-up: the attribute's own dataspace,
                             * so the selection callback can confirm a
                             * subscriber's encoded selection describes the
                             * same extent before its flat indices are
                             * trusted -- see H5VL__stream_selection_runs().
                             * Best-effort like push_type_enc above: a failed
                             * encode just leaves routing on the bounding
                             * span. */
                            H5VL__stream_encode_space(dspace, &push_space_enc, &push_space_enc_len);
                            /* No native chunk context: an attribute has no
                             * chunked/filtered storage to serve bytes from,
                             * so the zero-copy fast path never applies here
                             * and a subscriber's precision request always
                             * takes the temporary-dataset route. */
                            vs_tr_writer_push_data(file_obj->file_state->transport, physical_step, path,
                                                     payload_ptr, H5Tget_size(dtype), a_start, a_count,
                                                     push_type_enc, (uint64_t)push_type_enc_len, NULL, 0,
                                                     NULL, push_space_enc, (uint64_t)push_space_enc_len);
                            free(push_type_enc);
                            free(push_space_enc);
                        }
                    }
                    else if (vl_kind != H5VL_STREAM_VL_NONE && a_nelem > 0 && file_obj->file_state &&
                             file_obj->file_state->transport) {
                        /* Serialized, as the dataset push above: an
                         * attribute is always whole, elements 0..n-1. */
                        uint8_t *push_type_enc     = NULL, *push_space_enc = NULL;
                        size_t   push_type_enc_len = 0, push_space_enc_len = 0;

                        H5VL__stream_encode_type(dtype, &push_type_enc, &push_type_enc_len);
                        H5VL__stream_encode_space(dspace, &push_space_enc, &push_space_enc_len);
                        vs_tr_writer_push_opaque(file_obj->file_state->transport, physical_step, path,
                                                 entry_payload, (uint64_t)plen, 0, (uint64_t)a_nelem,
                                                 push_type_enc, (uint64_t)push_type_enc_len, push_space_enc,
                                                 (uint64_t)push_space_enc_len, VS_TR_DELIVERY_VL_SERIALIZED);
                        free(push_type_enc);
                        free(push_space_enc);
                    }
#endif
                }

                if (pending_for_wiring && pending_for_wiring[i].owner_wrapper) {
                    pending_for_wiring[i].owner_wrapper->under_object = attr;
                    pending_for_wiring[i].owner_wrapper->obj_state    = H5VL_STREAM_OBJ_LIVE;
                }
                else
                    H5VLattr_close(attr, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            }
            else if (kind == vs_Kind_Link)
                H5VL__stream_replay_link(file_obj, path, entry_payload, plen, step_root, physical_step);

            H5Tclose(dtype);
            H5Sclose(dspace);
            if (ddcpl >= 0)
                H5Pclose(ddcpl);
        }

        /* Fills in a resized-and-tail-written object's carried-forward
         * region (test/t_dset_resize.c case 3) -- must run after every
         * entry above has replayed (every replay_under[] object exists
         * and this step's own writes have already landed) and before any
         * of them close below. */
        H5VL__stream_carry_forward_resized(file_obj, entries, n_entries, replay_under, physical_step);

        /* Close every replayed dataset the application is not still holding
         * open via a placeholder handle -- see H5VL_stream_dataset_close(). */
        for (i = 0; i < n_entries; i++)
            if (needs_close[i] && replay_under[i])
                H5VLdataset_close(replay_under[i], file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    }

    /* Persist the manifest and payload themselves, for inspectability and
     * future transport reuse -- after every real entry, so they are never
     * part of what they describe. H5VL__stream_replay_ensure_group() covers
     * the empty-step case (no entries at all, so /step/<n>/ was never
     * otherwise created). */
    {
        H5VL_loc_params_t loc_params;
        hid_t              opaque_type = -1;
        void              *step_group  = NULL;
        char               name[32];

        memset(&loc_params, 0, sizeof(loc_params));
        loc_params.obj_type = H5I_GROUP;
        loc_params.type     = H5VL_OBJECT_BY_SELF;

        if (NULL == (step_group = H5VL__stream_replay_ensure_group(file_obj->under_object,
                                                                     file_obj->under_vol_id, step_root)) ||
            (opaque_type = H5Tcreate(H5T_OPAQUE, 1)) < 0) {
            if (step_group)
                H5VLgroup_close(step_group, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            ret_value = -1;
            goto done;
        }

        {
            hsize_t dims[1] = {(hsize_t)manifest_len};
            hid_t   space   = H5Screate_simple(1, dims, NULL);
            void   *mds;

            H5Tset_tag(opaque_type, "vol-stream manifest v1 (flatcc)");
            snprintf(name, sizeof(name), ".manifest");
            mds = H5VLdataset_create(step_group, &loc_params, file_obj->under_vol_id, name,
                                     H5P_LINK_CREATE_DEFAULT, opaque_type, space, H5P_DATASET_CREATE_DEFAULT,
                                     H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
            if (mds) {
                if (manifest_len > 0) {
                    const void *bufp = manifest_buf;
                    H5VLdataset_write(1, &mds, file_obj->under_vol_id, &opaque_type, &space, &space,
                                      H5P_DATASET_XFER_DEFAULT, &bufp, NULL);
                }
                H5VLdataset_close(mds, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            }
            H5Sclose(space);
        }

        if (H5VL__stream_stage_payload(file_obj->file_state)) {
            hsize_t dims[1] = {(hsize_t)payload_len};
            hid_t   space   = H5Screate_simple(1, dims, NULL);
            hid_t   pdcpl   = H5P_DATASET_CREATE_DEFAULT;
            void   *pds;

            H5Tset_tag(opaque_type, "vol-stream payload v1 (raw bytes, offsets in .manifest)");
            snprintf(name, sizeof(name), ".payload");

            /* Compress the staging payload. It holds the step's raw bytes,
             * and for a filtered dataset those are also written -- filtered
             * -- into the real object right beside it, so the step group
             * ends up storing the same data twice at very different cost.
             * Measured on a 2000-int GZIP dataset: the real object allocated
             * 48 bytes while .payload allocated the full 8000, making the
             * staging copy 167x the size of the data it stages.
             *
             * Deflating it here is generic (it applies to every step, not
             * only filtered datasets) and needs no format change: .payload
             * is an opaque byte array this connector both writes and reads,
             * so HDF5 transparently inflates it on the way back out and
             * H5VL__stream_reader_index_one_step() is unaffected.
             *
             * Entirely best-effort: without deflate available, or if any of
             * the property-list calls fail, this falls back to the previous
             * uncompressed layout rather than failing the commit. A single
             * whole-payload chunk keeps the reader's one-shot full read a
             * single chunk read. */
            if (payload_len > 0 && H5Zfilter_avail(H5Z_FILTER_DEFLATE) > 0) {
                hid_t c = H5Pcreate(H5P_DATASET_CREATE);

                if (c >= 0) {
                    if (H5Pset_chunk(c, 1, dims) < 0 || H5Pset_deflate(c, 1) < 0) {
                        H5Pclose(c);
                    }
                    else
                        pdcpl = c;
                }
            }

            pds = H5VLdataset_create(step_group, &loc_params, file_obj->under_vol_id, name,
                                     H5P_LINK_CREATE_DEFAULT, opaque_type, space, pdcpl,
                                     H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
            if (pds) {
                if (payload_len > 0) {
                    const void *bufp = payload_buf;
                    H5VLdataset_write(1, &pds, file_obj->under_vol_id, &opaque_type, &space, &space,
                                      H5P_DATASET_XFER_DEFAULT, &bufp, NULL);
                }
                H5VLdataset_close(pds, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            }
            if (pdcpl != H5P_DATASET_CREATE_DEFAULT)
                H5Pclose(pdcpl);
            H5Sclose(space);
        }

        H5VLgroup_close(step_group, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);

        H5Tclose(opaque_type);
    }

done:
#ifdef VOL_STREAM_HAVE_MERCURY
    /* The step's large pushes have been pulling from its payloads while the
     * rest of the replay ran; every caller frees those once this returns,
     * so the pulls complete here (see vs_tr_writer_release_sources()). */
    if (file_obj->file_state && file_obj->file_state->transport)
        vs_tr_writer_release_sources(file_obj->file_state->transport);
#endif
    free(replay_under);
    free(needs_close);
    free(step_root);

    return ret_value;
} /* end H5VL__stream_replay_manifest() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_replay_step
 *
 * Purpose:     M0-M6 behavior, unchanged: build this step's manifest and
 *              replay it immediately. What M7 adds lives in
 *              H5VL__stream_apply_queue_policy(), which calls this only
 *              when there is no reason to Block/Discard/Spill instead --
 *              see its comment. Kept as a separate, trivial function (not
 *              inlined into the caller) so every existing call site and
 *              this function's own long-standing doc comment on the
 *              M2-M6 replay design keep meaning exactly what they did
 *              before M7.
 *
 * Return:      Success:    0
 *              Failure:    -1 (the caller discards the pending buffer either
 *                          way -- a partial replay is not salvaged)
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_replay_step(H5VL_stream_t *file_obj)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;
    uint8_t                   *manifest_buf = NULL;
    size_t                     manifest_len = 0;
    uint8_t                   *payload_buf  = NULL;
    size_t                     payload_len  = 0;
    herr_t                     ret_value;

    /* The concatenated payload buffer is only worth building when something
     * will actually read it: the .payload staging dataset. Replay itself does
     * not need it here, because it is handed fs->pending and can read each
     * entry's own bytes. Skipping it removes one full-size copy of the step's
     * data, in both time and peak memory -- measured at ~6ms of a 33ms
     * end_step for a 64MB step (see H5VL__stream_build_manifest()). */
    if (H5VL__stream_build_manifest(fs, &manifest_buf, &manifest_len, &payload_buf, &payload_len,
                                      H5VL__stream_stage_payload(fs)) < 0)
        return -1;

#ifdef VOL_STREAM_HAVE_MERCURY
    /* The staged step's payloads are slices of one buffer: register it once
     * for every bulk push the step makes. */
    if (fs->transport && payload_buf && payload_len > 0)
        vs_tr_writer_add_region(fs->transport, payload_buf, (uint64_t)payload_len);
#endif
    ret_value = H5VL__stream_replay_manifest(file_obj, manifest_buf, manifest_len, payload_buf, fs->pending,
                                               fs->n_pending);

    flatcc_builder_free(manifest_buf);
    free(payload_buf);

    return ret_value;
} /* end H5VL__stream_replay_step() */

#ifdef H5_HAVE_PARALLEL
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_build_agg_manifest
 *
 * Purpose:     M6.5. The subset of H5VL__stream_build_manifest()'s pass 1
 *              that a heterogeneous parallel writer's ranks must exchange
 *              before they can replay collectively: DsetCreate entries
 *              (metadata only -- they never carry payload) and Attr entries
 *              (WITH payload, since H5Acreate/H5Awrite are collective
 *              metadata operations too, so every rank must replay the exact
 *              same attribute value, not just agree it exists). DsetWrite
 *              entries are deliberately excluded -- raw dataset I/O is
 *              independent, needs no cross-rank agreement, and its payload
 *              can be arbitrarily large, so it stays local and is replayed
 *              by H5VL__stream_replay_local_writes() instead, after this
 *              aggregated pass has ensured the target objects exist.
 *
 * Return:      Success:    0, with *out_buf/*out_payload_buf newly
 *                          allocated (caller frees: flatcc_builder_free()
 *                          for the former, free() for the latter)
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_build_agg_manifest(H5VL_stream_file_state_t *fs, uint8_t **out_buf, size_t *out_len,
                                  uint8_t **out_payload_buf, size_t *out_payload_len)
{
    flatcc_builder_t B;
    int               builder_ready = 0;
    vs_Entry_ref_t   *entry_refs    = NULL;
    size_t            n_refs        = 0;
    uint8_t          *payload_buf   = NULL;
    size_t            payload_cap   = 0;
    size_t            payload_len   = 0;
    uint8_t          *manifest_buf  = NULL;
    size_t            manifest_len  = 0;
    unsigned          maj, minor, rel;
    size_t            i;
    herr_t            ret_value = 0;

    if (NULL == (entry_refs = (vs_Entry_ref_t *)malloc((fs->n_pending ? fs->n_pending : 1) * sizeof(vs_Entry_ref_t)))) {
        ret_value = -1;
        goto done;
    }

    flatcc_builder_init(&B);
    builder_ready = 1;

    for (i = 0; i < fs->n_pending; i++) {
        H5VL_stream_pending_entry_t *pe = &fs->pending[i];
        uint8_t                     *type_enc  = NULL;
        uint8_t                     *space_enc = NULL;
        uint8_t                     *dcpl_enc  = NULL;
        size_t                       type_len  = 0;
        size_t                       space_len = 0;
        size_t                       dcpl_len  = 0;
        uint64_t                     this_off  = (uint64_t)payload_len;
        uint64_t                     this_len  = 0;

        if (pe->kind != vs_Kind_DsetCreate && pe->kind != vs_Kind_Attr)
            continue; /* DsetWrite -- stays local, see this function's comment */

        if (H5VL__stream_encode_type(pe->type_id, &type_enc, &type_len) < 0 ||
            H5VL__stream_encode_space(pe->space_id, &space_enc, &space_len) < 0 ||
            (pe->dcpl_id >= 0 && H5VL__stream_encode_dcpl(pe->dcpl_id, &dcpl_enc, &dcpl_len) < 0)) {
            free(type_enc);
            free(space_enc);
            free(dcpl_enc);
            ret_value = -1;
            goto done;
        }

        if (pe->kind == vs_Kind_Attr && pe->payload_len > 0) {
            if (payload_len + pe->payload_len > payload_cap) {
                size_t   new_cap = payload_cap ? payload_cap * 2 : 4096;
                uint8_t *grown;

                while (new_cap < payload_len + pe->payload_len)
                    new_cap *= 2;
                if (NULL == (grown = (uint8_t *)realloc(payload_buf, new_cap))) {
                    free(type_enc);
                    free(space_enc);
                    free(dcpl_enc);
                    ret_value = -1;
                    goto done;
                }
                payload_buf = grown;
                payload_cap = new_cap;
            }
            memcpy(payload_buf + payload_len, pe->payload, pe->payload_len);
            payload_len += pe->payload_len;
            this_len = (uint64_t)pe->payload_len;
        }

        vs_Entry_start(&B);
        vs_Entry_kind_add(&B, (vs_Kind_enum_t)pe->kind);
        vs_Entry_path_create_str(&B, pe->path);
        vs_Entry_type_enc_create(&B, type_enc, type_len);
        vs_Entry_space_enc_create(&B, space_enc, space_len);
        if (dcpl_enc)
            vs_Entry_dcpl_enc_create(&B, dcpl_enc, dcpl_len);
        vs_Entry_form_add(&B, vs_Payload_Raw);
        vs_Entry_payload_off_add(&B, this_off);
        vs_Entry_payload_len_add(&B, this_len);
        entry_refs[n_refs++] = vs_Entry_end(&B);

        free(type_enc);
        free(space_enc);
        free(dcpl_enc);
    }

    H5get_libversion(&maj, &minor, &rel);

    vs_Step_start_as_root(&B);
    vs_Step_physical_step_add(&B, fs->physical_step);
    vs_Step_wall_time_ns_add(&B, fs->wall_time_ns);
    vs_Step_hdf5_version_add(&B, (uint32_t)(maj * 1000000u + minor * 1000u + rel));
    if (n_refs > 0)
        vs_Step_entries_create(&B, entry_refs, n_refs);
    vs_Step_payload_bytes_add(&B, (uint64_t)payload_len);
    vs_Step_end_as_root(&B);

    if (NULL == (manifest_buf = (uint8_t *)flatcc_builder_finalize_buffer(&B, &manifest_len))) {
        ret_value = -1;
        goto done;
    }

    *out_buf          = manifest_buf;
    *out_len          = manifest_len;
    *out_payload_buf  = payload_buf;
    *out_payload_len  = payload_len;
    manifest_buf      = NULL;
    payload_buf       = NULL;

done:
    if (manifest_buf)
        flatcc_builder_free(manifest_buf);
    if (builder_ready)
        flatcc_builder_clear(&B);
    free(entry_refs);
    free(payload_buf);

    return ret_value;
} /* end H5VL__stream_build_agg_manifest() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_merge_agg_manifests
 *
 * Purpose:     M6.5. bufs[r]/lens[r] and payload_bufs[r]/payload_lens[r] are
 *              every rank's own H5VL__stream_build_agg_manifest() output
 *              (rank r's slot always at index r, an MPI_Allgatherv
 *              guarantee this function's caller relies on). Every rank
 *              calls this with identical input, so every rank's merge
 *              produces an identical result -- no further communication
 *              needed for the merge itself, only for gathering the raw
 *              per-rank data beforehand.
 *
 *              Walks ranks in ascending order, entries within a rank in
 *              original order, and deduplicates by (kind, path): the first
 *              occurrence wins, later ones (whether a genuine duplicate
 *              create from the ordinary "every rank creates the same
 *              object" case, or a same-path Attr with a different value
 *              from a different rank) are dropped. This is "first-seen-
 *              wins" for both DsetCreate and Attr -- for DsetCreate,
 *              harmless (a well-formed application creates the same shared
 *              object identically from every rank that touches it); for
 *              Attr, a real simplifying assumption for divergent per-rank
 *              values, documented in project_m6_status.md.
 *
 * Return:      Success:    0, with *out_merged_buf/*out_merged_payload/
 *                          *out_wiring newly allocated (caller frees:
 *                          flatcc_builder_free() for the first, free() for
 *                          the other two)
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_merge_agg_manifests(H5VL_stream_file_state_t *fs, uint8_t **bufs, int *lens,
                                   uint8_t **payload_bufs, int *payload_lens, int nranks, int my_rank,
                                   uint8_t **out_merged_buf, size_t *out_merged_len,
                                   uint8_t **out_merged_payload, size_t *out_merged_payload_len,
                                   H5VL_stream_pending_entry_t **out_wiring, size_t *out_n_wiring)
{
    typedef struct { int kind; char *path; } H5VL_stream_seen_key_t;

    flatcc_builder_t                 B;
    int                                builder_ready = 0;
    vs_Entry_ref_t                   *entry_refs = NULL;
    size_t                             cap_refs = 0, n_refs = 0;
    uint8_t                          *merged_payload = NULL;
    size_t                             merged_payload_cap = 0, merged_payload_len = 0;
    H5VL_stream_pending_entry_t     *wiring = NULL;
    size_t                             cap_wiring = 0, n_wiring = 0;
    H5VL_stream_seen_key_t          *seen = NULL;
    size_t                             n_seen = 0, cap_seen = 0;
    uint8_t                          *merged_buf = NULL;
    size_t                             merged_len = 0;
    unsigned                           maj, minor, rel;
    int                                 r;
    herr_t                             ret_value = 0;

    flatcc_builder_init(&B);
    builder_ready = 1;

    for (r = 0; r < nranks; r++) {
        vs_Step_table_t step;
        vs_Entry_vec_t  entries;
        size_t          n_entries, i;
        const uint8_t  *payload_buf_r = payload_bufs[r];

        if (lens[r] <= 0)
            continue;
        step    = vs_Step_as_root(bufs[r]);
        entries = step ? vs_Step_entries(step) : NULL;
        n_entries = entries ? vs_Entry_vec_len(entries) : 0;

        for (i = 0; i < n_entries; i++) {
            vs_Entry_table_t        e     = vs_Entry_vec_at(entries, i);
            vs_Kind_enum_t           kind  = vs_Entry_kind(e);
            const char              *path  = vs_Entry_path(e);
            flatbuffers_uint8_vec_t  type_enc  = vs_Entry_type_enc(e);
            flatbuffers_uint8_vec_t  space_enc = vs_Entry_space_enc(e);
            flatbuffers_uint8_vec_t  dcpl_enc  = vs_Entry_dcpl_enc(e);
            uint64_t                 poff  = vs_Entry_payload_off(e);
            uint64_t                 plen  = vs_Entry_payload_len(e);
            uint64_t                 new_off;
            size_t                   si;
            int                      dup = 0;

            for (si = 0; si < n_seen; si++)
                if (seen[si].kind == (int)kind && strcmp(seen[si].path, path) == 0) {
                    dup = 1;
                    break;
                }
            if (dup)
                continue;

            if (n_seen == cap_seen) {
                size_t                    new_cap = cap_seen ? cap_seen * 2 : 16;
                H5VL_stream_seen_key_t *grown   = (H5VL_stream_seen_key_t *)realloc(seen, new_cap * sizeof(*seen));

                if (!grown) {
                    ret_value = -1;
                    goto done;
                }
                seen     = grown;
                cap_seen = new_cap;
            }
            seen[n_seen].kind = (int)kind;
            if (NULL == (seen[n_seen].path = strdup(path))) {
                ret_value = -1;
                goto done;
            }
            n_seen++;

            new_off = (uint64_t)merged_payload_len;
            if (plen > 0) {
                if (merged_payload_len + plen > merged_payload_cap) {
                    size_t   new_cap = merged_payload_cap ? merged_payload_cap * 2 : 4096;
                    uint8_t *grown;

                    while (new_cap < merged_payload_len + plen)
                        new_cap *= 2;
                    if (NULL == (grown = (uint8_t *)realloc(merged_payload, new_cap))) {
                        ret_value = -1;
                        goto done;
                    }
                    merged_payload = grown;
                    merged_payload_cap = new_cap;
                }
                memcpy(merged_payload + merged_payload_len, payload_buf_r + poff, plen);
                merged_payload_len += plen;
            }

            vs_Entry_start(&B);
            vs_Entry_kind_add(&B, kind);
            vs_Entry_path_create_str(&B, path);
            vs_Entry_type_enc_create(&B, type_enc, flatbuffers_uint8_vec_len(type_enc));
            vs_Entry_space_enc_create(&B, space_enc, flatbuffers_uint8_vec_len(space_enc));
            if (dcpl_enc && flatbuffers_uint8_vec_len(dcpl_enc) > 0)
                vs_Entry_dcpl_enc_create(&B, dcpl_enc, flatbuffers_uint8_vec_len(dcpl_enc));
            vs_Entry_form_add(&B, vs_Payload_Raw);
            vs_Entry_payload_off_add(&B, new_off);
            vs_Entry_payload_len_add(&B, plen);

            if (n_refs == cap_refs) {
                size_t          new_cap = cap_refs ? cap_refs * 2 : 16;
                vs_Entry_ref_t *grown   = (vs_Entry_ref_t *)realloc(entry_refs, new_cap * sizeof(*entry_refs));

                if (!grown) {
                    ret_value = -1;
                    goto done;
                }
                entry_refs = grown;
                cap_refs   = new_cap;
            }
            entry_refs[n_refs] = vs_Entry_end(&B);

            /* Wiring: only for entries this rank itself originated -- every
             * other slot stays zeroed (NULL owner_wrapper), which
             * H5VL__stream_replay_manifest() already treats as "close
             * immediately", exactly correct since only the originating
             * rank ever has an application-level placeholder handle open
             * for it. See H5VL__stream_replay_manifest()'s pending_for_
             * wiring comment. */
            if (n_wiring == cap_wiring) {
                size_t                          new_cap = cap_wiring ? cap_wiring * 2 : 16;
                H5VL_stream_pending_entry_t *grown   =
                    (H5VL_stream_pending_entry_t *)realloc(wiring, new_cap * sizeof(*wiring));

                if (!grown) {
                    ret_value = -1;
                    goto done;
                }
                wiring     = grown;
                cap_wiring = new_cap;
            }
            memset(&wiring[n_wiring], 0, sizeof(wiring[n_wiring]));
            if (r == my_rank) {
                size_t pj;

                for (pj = 0; pj < fs->n_pending; pj++)
                    if (fs->pending[pj].kind == (int)kind && strcmp(fs->pending[pj].path, path) == 0) {
                        wiring[n_wiring].owner_wrapper = fs->pending[pj].owner_wrapper;
                        break;
                    }
            }
            n_wiring++;
            n_refs++;
        }
    }

    H5get_libversion(&maj, &minor, &rel);

    vs_Step_start_as_root(&B);
    vs_Step_physical_step_add(&B, fs->physical_step);
    vs_Step_wall_time_ns_add(&B, fs->wall_time_ns);
    vs_Step_hdf5_version_add(&B, (uint32_t)(maj * 1000000u + minor * 1000u + rel));
    if (n_refs > 0)
        vs_Step_entries_create(&B, entry_refs, n_refs);
    vs_Step_payload_bytes_add(&B, (uint64_t)merged_payload_len);
    vs_Step_end_as_root(&B);

    if (NULL == (merged_buf = (uint8_t *)flatcc_builder_finalize_buffer(&B, &merged_len))) {
        ret_value = -1;
        goto done;
    }

    *out_merged_buf         = merged_buf;
    *out_merged_len         = merged_len;
    *out_merged_payload     = merged_payload;
    *out_merged_payload_len = merged_payload_len;
    *out_wiring             = wiring;
    *out_n_wiring           = n_wiring;
    merged_buf     = NULL;
    merged_payload = NULL;
    wiring         = NULL;

done:
    if (merged_buf)
        flatcc_builder_free(merged_buf);
    if (builder_ready)
        flatcc_builder_clear(&B);
    free(entry_refs);
    free(merged_payload);
    free(wiring);
    {
        size_t si;

        for (si = 0; si < n_seen; si++)
            free(seen[si].path);
        free(seen);
    }

    return ret_value;
} /* end H5VL__stream_merge_agg_manifests() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_write_replica
 *
 * Purpose:     M6.5. Reopen "/step/<physical_step><rel_path>" by path and
 *              issue one real H5VLdataset_write() of payload against
 *              space_id/type_id. Factored out of H5VL__stream_replay_local_
 *              writes() so the concentrator path below
 *              (H5VL__stream_recv_and_write_entry()) can perform the exact
 *              same write on behalf of a payload that arrived over MPI
 *              instead of from this rank's own pending[] array -- the file
 *              ends up with byte-identical content either way, since the
 *              path/type/space/payload are all that ever mattered.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_write_replica(H5VL_stream_t *file_obj, uint64_t physical_step, const char *rel_path,
                            hid_t type_id, hid_t space_id, const void *payload)
{
    char               step_root[32];
    char              *full_path;
    size_t             full_len;
    H5VL_loc_params_t  loc_params;
    void              *real;
    hid_t              mem_space = -1;
    hssize_t           n_elem;
    herr_t             ret_value = 0;

    snprintf(step_root, sizeof(step_root), "/step/%llu", (unsigned long long)physical_step);

    full_len = strlen(step_root) + strlen(rel_path) + 1;
    if (NULL == (full_path = (char *)malloc(full_len)))
        return -1;
    snprintf(full_path, full_len, "%s%s", step_root, rel_path);

    memset(&loc_params, 0, sizeof(loc_params));
    loc_params.obj_type = H5I_FILE;
    loc_params.type     = H5VL_OBJECT_BY_SELF;

    real = H5VLdataset_open(file_obj->under_object, &loc_params, file_obj->under_vol_id, full_path,
                              H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
    free(full_path);
    if (!real)
        return -1;

    if ((n_elem = H5Sget_select_npoints(space_id)) < 0) {
        H5VLdataset_close(real, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
        return -1;
    }
    {
        hsize_t n_elem_h = (hsize_t)n_elem;

        if ((mem_space = H5Screate_simple(1, &n_elem_h, NULL)) < 0) {
            H5VLdataset_close(real, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
            return -1;
        }
    }

    {
        herr_t w = H5VLdataset_write(1, &real, file_obj->under_vol_id, &type_id, &mem_space, &space_id,
                                      H5P_DATASET_XFER_DEFAULT, &payload, NULL);

        H5Sclose(mem_space);
        H5VLdataset_close(real, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
        if (w < 0)
            ret_value = -1;
    }

    return ret_value;
} /* end H5VL__stream_write_replica() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_replay_local_writes
 *
 * Purpose:     M6.5. The independent half of a heterogeneous parallel
 *              writer's replay: this rank's own DsetWrite entries, applied
 *              after H5VL__stream_merge_agg_manifests()'s collective pass
 *              has ensured every target object exists (whether this rank
 *              or another one originated its creation). DsetWrite entries
 *              always have a matching DsetCreate earlier in the same step
 *              (the capture side never lets one exist otherwise), so
 *              H5VL__stream_write_replica()'s reopen-by-path always
 *              succeeds once the collective pass has run.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_replay_local_writes(H5VL_stream_t *file_obj, uint64_t physical_step)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;
    size_t                     i;

    for (i = 0; i < fs->n_pending; i++) {
        H5VL_stream_pending_entry_t *pe = &fs->pending[i];

        if (pe->kind != vs_Kind_DsetWrite)
            continue;

        if (H5VL__stream_write_replica(file_obj, physical_step, pe->path, pe->type_id, pe->space_id,
                                        pe->payload) < 0)
            return -1;
    }

    return 0;
} /* end H5VL__stream_replay_local_writes() */

/*-------------------------------------------------------------------------
 * H5VL__stream_concentration_factor: how many consecutive writer ranks
 * share one I/O concentrator (Subfiling VFD's sf_topology_t/
 * n_io_concentrators, mirrored here at the application level). 1 (the
 * unset default) means "no concentration", exactly M6.5's first
 * increment -- every rank still does its own raw-data I/O directly.
 * VOL_STREAM_CONCENTRATION opts in explicitly, same convention as
 * VOL_STREAM_NA/VOL_STREAM_SPILL_DIR, so this is fully backward
 * compatible unless requested.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_concentration_factor(const H5VL_stream_file_state_t *fs)
{
    const char *s = getenv("VOL_STREAM_CONCENTRATION");
    long        v;

    if (!s || !*s)
        v = (long)fs->cfg_concentration;
    else
        v = strtol(s, NULL, 10);
    return (v > 1) ? (int)v : 1;
} /* end H5VL__stream_concentration_factor() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_send_write_entry_to_concentrator
 *
 * Purpose:     M6.5 concentrator topology. Ship one DsetWrite pending
 *              entry to the rank that will perform the actual I/O on this
 *              rank's behalf: [path][type_enc][space_enc][payload], each
 *              length-prefixed with a uint64_t, one MPI_Send per entry.
 *              type_enc/space_enc reuse H5VL__stream_encode_type()/
 *              H5VL__stream_encode_space() -- the same H5Tencode()/
 *              H5Sencode2() idiom this file already uses to move a
 *              type/dataspace's id across a process boundary (see the
 *              manifest replay code above), so an arbitrary selection
 *              survives the trip, not just a 1-D contiguous slice.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_send_write_entry_to_concentrator(const H5VL_stream_pending_entry_t *pe, int concentrator,
                                               MPI_Comm comm)
{
    uint8_t *type_enc = NULL, *space_enc = NULL;
    size_t   type_len = 0, space_len = 0;
    size_t   path_len = strlen(pe->path);
    uint8_t *msg      = NULL;
    size_t   msg_len, off = 0;
    herr_t   ret_value = 0;

    if (H5VL__stream_encode_type(pe->type_id, &type_enc, &type_len) < 0 ||
        H5VL__stream_encode_space(pe->space_id, &space_enc, &space_len) < 0) {
        ret_value = -1;
        goto done;
    }

    msg_len = 4 * sizeof(uint64_t) + path_len + type_len + space_len + pe->payload_len;
    if (NULL == (msg = (uint8_t *)malloc(msg_len))) {
        ret_value = -1;
        goto done;
    }

    {
        /* Native byte order is deliberate here, unlike the VL wire form's
         * length tag (see H5VL__stream_put_u64le()), which had to be pinned
         * to little-endian. The difference is where the bytes go: this
         * message is a transient MPI_Send between ranks of one job, decoded
         * by the matching receive below, so both ends are the same build on
         * the same architecture. The VL tag lands in a *file*, which can be
         * read years later on a machine of the opposite endianness.
         *
         * If heterogeneous-endianness MPI jobs ever become a target, this
         * needs the same treatment -- but MPI_BYTE performs no conversion,
         * so that would be a deliberate change rather than an oversight. */
        uint64_t v;

        v = (uint64_t)path_len;
        memcpy(msg + off, &v, sizeof(v));
        off += sizeof(v);
        memcpy(msg + off, pe->path, path_len);
        off += path_len;

        v = (uint64_t)type_len;
        memcpy(msg + off, &v, sizeof(v));
        off += sizeof(v);
        memcpy(msg + off, type_enc, type_len);
        off += type_len;

        v = (uint64_t)space_len;
        memcpy(msg + off, &v, sizeof(v));
        off += sizeof(v);
        memcpy(msg + off, space_enc, space_len);
        off += space_len;

        v = (uint64_t)pe->payload_len;
        memcpy(msg + off, &v, sizeof(v));
        off += sizeof(v);
        if (pe->payload_len > 0)
            memcpy(msg + off, pe->payload, pe->payload_len);
    }

    if (MPI_SUCCESS != MPI_Send(msg, (int)msg_len, MPI_BYTE, concentrator, 9102, comm))
        ret_value = -1;

done:
    free(type_enc);
    free(space_enc);
    free(msg);
    return ret_value;
} /* end H5VL__stream_send_write_entry_to_concentrator() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_recv_entry
 *
 * Purpose:     M6.5 concentrator topology. The receive side of
 *              H5VL__stream_send_write_entry_to_concentrator(): MPI_Probe
 *              to learn the incoming message's exact size (entries are
 *              variable-length -- payload size differs per write), decode
 *              the type/space back into real ids via H5Tdecode2()/
 *              H5Sdecode() (mirrors how H5VL__stream_replay_manifest()
 *              already decodes a manifest entry's type_enc/space_enc).
 *              Decode-only, deliberately: H5VL__stream_replay_concentrated_
 *              writes() gathers every member's jobs before writing any of
 *              them, so a shared target path opens once instead of once
 *              per contributing entry -- see its own comment. *job_out
 *              takes ownership of the raw recv buffer and the decoded
 *              type_id/space_id; the caller frees them (H5VL__stream_
 *              concentrated_job_release() at the end of the replay pass).
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_recv_entry(int source, MPI_Comm comm, H5VL_stream_concentrated_job_t *job_out)
{
    MPI_Status status;
    int        count = 0;
    uint8_t   *msg  = NULL;
    size_t     off  = 0;
    uint64_t   v;
    char      *path = NULL;
    uint8_t   *type_enc, *space_enc, *payload;
    hid_t      type_id = -1, space_id = -1;

    if (MPI_SUCCESS != MPI_Probe(source, 9102, comm, &status))
        return -1;
    MPI_Get_count(&status, MPI_BYTE, &count);
    if (NULL == (msg = (uint8_t *)malloc((size_t)count)))
        return -1;
    if (MPI_SUCCESS != MPI_Recv(msg, count, MPI_BYTE, source, 9102, comm, MPI_STATUS_IGNORE)) {
        free(msg);
        return -1;
    }

    memcpy(&v, msg + off, sizeof(v));
    off += sizeof(v);
    if (NULL == (path = (char *)malloc((size_t)v + 1))) {
        free(msg);
        return -1;
    }
    memcpy(path, msg + off, (size_t)v);
    path[v] = '\0';
    off += (size_t)v;

    memcpy(&v, msg + off, sizeof(v));
    off += sizeof(v);
    type_enc = msg + off;
    off += (size_t)v;
    if ((type_id = H5Tdecode2(type_enc, (size_t)v)) < 0) {
        free(path);
        free(msg);
        return -1;
    }

    memcpy(&v, msg + off, sizeof(v));
    off += sizeof(v);
    space_enc = msg + off;
    off += (size_t)v;
    if ((space_id = H5Sdecode(space_enc)) < 0) {
        H5Tclose(type_id);
        free(path);
        free(msg);
        return -1;
    }

    memcpy(&v, msg + off, sizeof(v));
    off += sizeof(v);
    payload = msg + off;

    job_out->path      = path;
    job_out->type_id   = type_id;
    job_out->space_id  = space_id;
    job_out->payload   = payload;
    job_out->recv_msg  = msg;
    job_out->recv_path = path;
    return 0;
} /* end H5VL__stream_recv_entry() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_job_list_append
 *
 * Purpose:     M6.5 concentrator topology. Growable-array append for the
 *              job list H5VL__stream_replay_concentrated_writes() gathers
 *              before issuing any I/O -- same cap-doubling convention as
 *              H5VL__stream_pending_append()'s fs->pending array.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_job_list_append(H5VL_stream_concentrated_job_t **jobs, size_t *n_jobs, size_t *cap_jobs,
                              const char *path, hid_t type_id, hid_t space_id, const void *payload,
                              uint8_t *recv_msg, char *recv_path)
{
    if (*n_jobs == *cap_jobs) {
        size_t                           new_cap = *cap_jobs ? *cap_jobs * 2 : 8;
        H5VL_stream_concentrated_job_t *grown;

        if (NULL == (grown = (H5VL_stream_concentrated_job_t *)realloc(
                         *jobs, new_cap * sizeof(H5VL_stream_concentrated_job_t))))
            return -1;
        *jobs     = grown;
        *cap_jobs = new_cap;
    }

    (*jobs)[*n_jobs].path      = path;
    (*jobs)[*n_jobs].type_id   = type_id;
    (*jobs)[*n_jobs].space_id  = space_id;
    (*jobs)[*n_jobs].payload   = payload;
    (*jobs)[*n_jobs].recv_msg  = recv_msg;
    (*jobs)[*n_jobs].recv_path = recv_path;
    (*n_jobs)++;
    return 0;
} /* end H5VL__stream_job_list_append() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_replay_concentrated_writes
 *
 * Purpose:     M6.5's remaining scope: route DsetWrite entries through a
 *              Subfiling-style I/O-concentrator topology instead of every
 *              rank touching the underlying file directly (see the
 *              dev-plan.md M6.5 exit gate's "...routed through at least
 *              one concentrator that aggregates more than one writer
 *              rank"). Ranks are partitioned into contiguous groups of
 *              group_size; the first rank in each group is that group's
 *              concentrator. A non-concentrator rank ships each of its own
 *              DsetWrite entries to its concentrator
 *              (H5VL__stream_send_write_entry_to_concentrator()); the
 *              concentrator gathers its own entries plus every other
 *              group member's (H5VL__stream_recv_entry(), decode-only) into
 *              one job list *before* issuing any I/O, then groups that
 *              list by path.
 *
 *              This is the follow-up the file's earlier comment here
 *              deferred: entries sharing a path -- whether they are this
 *              rank's own or arrived from a member, and regardless of
 *              which member -- now share a single H5VLdataset_open()/
 *              H5VLdataset_close() pair instead of one pair per entry.
 *              Each entry still gets its own H5VLdataset_write() call, in
 *              exactly the original relative order (own entries first,
 *              then members in ascending rank order, each member's own
 *              entry order) -- deliberately not merged into one multi-
 *              write via H5VLdataset_write()'s count>1 form, since that
 *              would mean building one combined destination selection via
 *              H5Sselect_hyperslab(..., H5S_SELECT_OR, ...) across
 *              contributors and a matching flattened memory-side gather
 *              buffer in the file selection's own iteration order --
 *              exactly the H5Sselect_project_intersection()-shaped
 *              selection algebra the earlier version of this comment
 *              named and deferred, and still not attempted: HDF5 does not
 *              document a same-dataset-repeated-in-one-multi-write-call
 *              ordering guarantee strong enough to trust for overlapping
 *              regions without much deeper verification than this session
 *              can give it. What's implemented here is the same reopen
 *              elimination described as "the current cost" (repeated
 *              open/close, not repeated write, per entry), so per-entry
 *              write semantics -- and therefore file content -- are
 *              unchanged from the non-batched path; only how many times
 *              a shared target dataset is opened and closed goes down.
 *
 *              Deadlock-safety: a non-concentrator rank's sends never wait
 *              on anything from its concentrator, and a concentrator
 *              receives from its members in a fixed order, one member's
 *              entire entry count at a time -- a bipartite, acyclic
 *              communication pattern (members only ever talk to their own
 *              concentrator), so ordinary blocking MPI_Send/MPI_Recv
 *              cannot deadlock regardless of message size or how far
 *              ahead/behind any one rank runs. Gathering before writing
 *              does not change this: every receive still happens before
 *              any write, exactly as before, just deferred slightly later
 *              within that same "before" window.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_replay_concentrated_writes(H5VL_stream_t *file_obj, uint64_t physical_step, int group_size)
{
    H5VL_stream_file_state_t       *fs           = file_obj->file_state;
    int                              my_rank      = fs->mpi_rank;
    int                              nranks       = fs->mpi_size;
    int                              concentrator = (my_rank / group_size) * group_size;
    int                              group_end    = concentrator + group_size;
    size_t                           i;
    int                              m;
    herr_t                           ret_value = 0;
    H5VL_stream_concentrated_job_t *jobs      = NULL;
    size_t                           n_jobs = 0, cap_jobs = 0;
    int                             *done_flag = NULL;

    if (group_end > nranks)
        group_end = nranks;

    if (my_rank != concentrator) {
        int n_entries = 0;

        for (i = 0; i < fs->n_pending; i++)
            if (fs->pending[i].kind == vs_Kind_DsetWrite)
                n_entries++;

        if (MPI_SUCCESS != MPI_Send(&n_entries, 1, MPI_INT, concentrator, 9101, fs->comm))
            return -1;

        for (i = 0; i < fs->n_pending; i++) {
            if (fs->pending[i].kind != vs_Kind_DsetWrite)
                continue;
            if (H5VL__stream_send_write_entry_to_concentrator(&fs->pending[i], concentrator, fs->comm) < 0)
                return -1;
        }

        if (n_entries > 0)
            printf("  rank %d routed %d DsetWrite entries through concentrator %d\n", my_rank, n_entries,
                   concentrator);

        return 0;
    }

    /* This rank is a concentrator: gather its own entries first (borrowed
     * straight from fs->pending[] -- recv_msg/recv_path NULL, nothing to
     * free for these), exactly the same set H5VL__stream_replay_local_
     * writes() would have used. */
    for (i = 0; i < fs->n_pending; i++) {
        H5VL_stream_pending_entry_t *pe = &fs->pending[i];

        if (pe->kind != vs_Kind_DsetWrite)
            continue;
        if (H5VL__stream_job_list_append(&jobs, &n_jobs, &cap_jobs, pe->path, pe->type_id, pe->space_id,
                                          pe->payload, NULL, NULL) < 0) {
            ret_value = -1;
            goto done;
        }
    }

    for (m = concentrator + 1; m < group_end; m++) {
        int n_entries = 0, k;

        if (MPI_SUCCESS != MPI_Recv(&n_entries, 1, MPI_INT, m, 9101, fs->comm, MPI_STATUS_IGNORE)) {
            ret_value = -1;
            goto done;
        }

        for (k = 0; k < n_entries; k++) {
            H5VL_stream_concentrated_job_t job;

            memset(&job, 0, sizeof(job));
            if (H5VL__stream_recv_entry(m, fs->comm, &job) < 0) {
                ret_value = -1;
                goto done;
            }
            if (H5VL__stream_job_list_append(&jobs, &n_jobs, &cap_jobs, job.path, job.type_id, job.space_id,
                                              job.payload, job.recv_msg, job.recv_path) < 0) {
                H5Tclose(job.type_id);
                H5Sclose(job.space_id);
                free(job.recv_msg);
                free(job.recv_path);
                ret_value = -1;
                goto done;
            }
        }

        if (n_entries > 0)
            printf("  concentrator rank %d wrote %d DsetWrite entries on behalf of rank %d\n", my_rank,
                   n_entries, m);
    }

    /* Every job gathered, none written yet. Now group by path: for each
     * not-yet-written job (in original order), open its dataset once and
     * write every remaining job sharing that path before closing it. */
    if (n_jobs > 0 && NULL == (done_flag = (int *)calloc(n_jobs, sizeof(int)))) {
        ret_value = -1;
        goto done;
    }

    for (i = 0; i < n_jobs; i++) {
        char               step_root[32];
        char              *full_path;
        size_t             full_len;
        H5VL_loc_params_t  loc_params;
        void              *real;
        size_t             j;

        if (done_flag[i])
            continue;

        snprintf(step_root, sizeof(step_root), "/step/%llu", (unsigned long long)physical_step);
        full_len = strlen(step_root) + strlen(jobs[i].path) + 1;
        if (NULL == (full_path = (char *)malloc(full_len))) {
            ret_value = -1;
            goto done;
        }
        snprintf(full_path, full_len, "%s%s", step_root, jobs[i].path);

        memset(&loc_params, 0, sizeof(loc_params));
        loc_params.obj_type = H5I_FILE;
        loc_params.type     = H5VL_OBJECT_BY_SELF;
        real = H5VLdataset_open(file_obj->under_object, &loc_params, file_obj->under_vol_id, full_path,
                                  H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
        free(full_path);
        if (!real) {
            ret_value = -1;
            goto done;
        }

        for (j = i; j < n_jobs; j++) {
            hid_t    mem_space;
            hssize_t n_elem;
            hsize_t  n_elem_h;

            if (done_flag[j] || strcmp(jobs[j].path, jobs[i].path) != 0)
                continue;

            if ((n_elem = H5Sget_select_npoints(jobs[j].space_id)) < 0) {
                H5VLdataset_close(real, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                ret_value = -1;
                goto done;
            }
            n_elem_h = (hsize_t)n_elem;
            if ((mem_space = H5Screate_simple(1, &n_elem_h, NULL)) < 0) {
                H5VLdataset_close(real, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                ret_value = -1;
                goto done;
            }

            {
                herr_t w = H5VLdataset_write(1, &real, file_obj->under_vol_id, &jobs[j].type_id, &mem_space,
                                              &jobs[j].space_id, H5P_DATASET_XFER_DEFAULT, &jobs[j].payload,
                                              NULL);

                H5Sclose(mem_space);
                if (w < 0) {
                    H5VLdataset_close(real, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
                    ret_value = -1;
                    goto done;
                }
            }
            done_flag[j] = 1;
        }

        H5VLdataset_close(real, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    }

done:
    free(done_flag);
    for (i = 0; i < n_jobs; i++)
        if (jobs[i].recv_msg) {
            H5Tclose(jobs[i].type_id);
            H5Sclose(jobs[i].space_id);
            free(jobs[i].recv_msg);
            free(jobs[i].recv_path);
        }
    free(jobs);
    return ret_value;
} /* end H5VL__stream_replay_concentrated_writes() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_replay_step_parallel
 *
 * Purpose:     M6.5's replacement for H5VL__stream_replay_step() when the
 *              writer is parallel (fs->has_comm): supports heterogeneous
 *              per-rank object sets -- rank 0 creating a dataset rank 1
 *              never touches -- which M6's first increment explicitly could
 *              not (every rank had to create the identical object set,
 *              relying on ordinary parallel HDF5 collective-create
 *              semantics with no connector-level help).
 *
 *              The mechanism: every rank encodes its own create-kind
 *              entries (DsetCreate, Attr -- metadata only for the former,
 *              full payload for the latter, see H5VL__stream_build_agg_
 *              manifest()'s comment) and exchanges them with every other
 *              rank via two MPI_Allgatherv calls (sizes gathered first via
 *              MPI_Allgather, then the variable-length payloads). Every
 *              rank then independently computes the identical deterministic
 *              merge (H5VL__stream_merge_agg_manifests()) and replays that
 *              SAME merged set collectively (H5VL__stream_replay_manifest()
 *              -- the ordinary H5Dcreate2()/H5Acreate2() collective-
 *              metadata calls this connector has always used, now just
 *              covering the union of what every rank asked for rather than
 *              only this rank's own subset). Finally, each rank replays
 *              its own DsetWrite entries -- directly
 *              (H5VL__stream_replay_local_writes()) by default, or routed
 *              through a Subfiling-style I/O-concentrator topology
 *              (H5VL__stream_replay_concentrated_writes()) when
 *              VOL_STREAM_CONCENTRATION opts in (see that function's
 *              comment) -- now that every target object exists.
 *
 *              M7's queue policy is not yet integrated with this parallel
 *              path; end_step()'s Block/Discard/Spill handling still only
 *              applies to the serial (!has_comm) path. See docs/dev-plan.md's
 *              M6.5 section.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_replay_step_parallel(H5VL_stream_t *file_obj)
{
    H5VL_stream_file_state_t    *fs = file_obj->file_state;
    uint8_t                      *my_buf = NULL, *my_payload = NULL;
    size_t                         my_len = 0, my_payload_len = 0;
    int                            my_rank = fs->mpi_rank, nranks = fs->mpi_size;
    int                           *lens = NULL, *payload_lens = NULL, *displs = NULL, *payload_displs = NULL;
    uint8_t                       *all_bufs_flat = NULL, *all_payloads_flat = NULL;
    uint8_t                      **bufs = NULL, **payload_bufs = NULL;
    uint8_t                       *merged_buf = NULL, *merged_payload = NULL;
    size_t                          merged_len = 0, merged_payload_len = 0;
    H5VL_stream_pending_entry_t *wiring = NULL;
    size_t                          n_wiring = 0;
    int                            my_len_i, my_payload_len_i;
    herr_t                         ret_value = 0;
    int                            r;

    if (H5VL__stream_build_agg_manifest(fs, &my_buf, &my_len, &my_payload, &my_payload_len) < 0)
        return -1;
    if (!my_payload) /* MPI_Allgatherv wants a valid pointer even for a 0-length send */
        my_payload = (uint8_t *)malloc(1);

    my_len_i         = (int)my_len;
    my_payload_len_i = (int)my_payload_len;

    if (NULL == (lens = (int *)malloc((size_t)nranks * sizeof(int))) ||
        NULL == (payload_lens = (int *)malloc((size_t)nranks * sizeof(int))) ||
        NULL == (displs = (int *)malloc((size_t)nranks * sizeof(int))) ||
        NULL == (payload_displs = (int *)malloc((size_t)nranks * sizeof(int)))) {
        ret_value = -1;
        goto done;
    }

    if (MPI_SUCCESS != MPI_Allgather(&my_len_i, 1, MPI_INT, lens, 1, MPI_INT, fs->comm) ||
        MPI_SUCCESS != MPI_Allgather(&my_payload_len_i, 1, MPI_INT, payload_lens, 1, MPI_INT, fs->comm)) {
        ret_value = -1;
        goto done;
    }

    {
        int total = 0, ptotal = 0;

        for (r = 0; r < nranks; r++) {
            displs[r] = total;
            total += lens[r];
            payload_displs[r] = ptotal;
            ptotal += payload_lens[r];
        }
        if (NULL == (all_bufs_flat = (uint8_t *)malloc(total > 0 ? (size_t)total : 1)) ||
            NULL == (all_payloads_flat = (uint8_t *)malloc(ptotal > 0 ? (size_t)ptotal : 1))) {
            ret_value = -1;
            goto done;
        }
    }

    if (MPI_SUCCESS !=
            MPI_Allgatherv(my_buf, my_len_i, MPI_BYTE, all_bufs_flat, lens, displs, MPI_BYTE, fs->comm) ||
        MPI_SUCCESS != MPI_Allgatherv(my_payload, my_payload_len_i, MPI_BYTE, all_payloads_flat, payload_lens,
                                        payload_displs, MPI_BYTE, fs->comm)) {
        ret_value = -1;
        goto done;
    }

    if (NULL == (bufs = (uint8_t **)malloc((size_t)nranks * sizeof(uint8_t *))) ||
        NULL == (payload_bufs = (uint8_t **)malloc((size_t)nranks * sizeof(uint8_t *)))) {
        ret_value = -1;
        goto done;
    }
    for (r = 0; r < nranks; r++) {
        bufs[r]         = all_bufs_flat + displs[r];
        payload_bufs[r] = all_payloads_flat + payload_displs[r];
    }

    if (H5VL__stream_merge_agg_manifests(fs, bufs, lens, payload_bufs, payload_lens, nranks, my_rank,
                                           &merged_buf, &merged_len, &merged_payload, &merged_payload_len,
                                           &wiring, &n_wiring) < 0) {
        ret_value = -1;
        goto done;
    }

    if (H5VL__stream_replay_manifest(file_obj, merged_buf, merged_len, merged_payload, wiring, n_wiring) < 0) {
        ret_value = -1;
        goto done;
    }

    {
        int group_size = H5VL__stream_concentration_factor(fs);
        herr_t write_ret = (group_size > 1)
                                ? H5VL__stream_replay_concentrated_writes(file_obj, fs->physical_step, group_size)
                                : H5VL__stream_replay_local_writes(file_obj, fs->physical_step);

        if (write_ret < 0) {
            ret_value = -1;
            goto done;
        }
    }

done:
    flatcc_builder_free(my_buf);
    free(my_payload);
    free(lens);
    free(payload_lens);
    free(displs);
    free(payload_displs);
    free(all_bufs_flat);
    free(all_payloads_flat);
    free(bufs);
    free(payload_bufs);
    flatcc_builder_free(merged_buf);
    free(merged_payload);
    free(wiring);

    return ret_value;
} /* end H5VL__stream_replay_step_parallel() */
#endif /* H5_HAVE_PARALLEL */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_discard_step
 *
 * Purpose:     M7's Discard (and, as a building block, Spill) queue policy:
 *              materialize an empty /step/<physical_step>/ placeholder --
 *              satisfying the reader index's hard contiguity requirement
 *              (H5VL__stream_reader_build_index(): "physical steps are
 *              always 0..n-1, contiguous", a gap makes a reader refuse the
 *              whole file as foreign) -- without replaying any of this
 *              step's real entries into it. A reader landing on this step
 *              via sequential H5Fbegin_step() finds the group exists but
 *              nothing new: H5VL__stream_path_index_resolve()'s "largest
 *              physical step <= current with an entry" already falls back
 *              to the last real value with no code change needed here.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_discard_step(H5VL_stream_t *file_obj)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;
    char                       step_root[32];
    void                      *step_group;

    snprintf(step_root, sizeof(step_root), "/step/%llu", (unsigned long long)fs->physical_step);

    if (NULL ==
        (step_group = H5VL__stream_replay_ensure_group(file_obj->under_object, file_obj->under_vol_id, step_root)))
        return -1;
    H5VLgroup_close(step_group, file_obj->under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);

    return 0;
} /* end H5VL__stream_discard_step() */

#ifdef VOL_STREAM_HAVE_BAKE
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_spill_step
 *
 * Purpose:     M7's Spill queue policy. Creates the same empty placeholder
 *              H5VL__stream_discard_step() does (contiguity), then builds
 *              this step's manifest+payload (H5VL__stream_build_manifest(),
 *              the cheap half of ordinary replay -- no H5Dcreate2()/
 *              H5Awrite() etc. against the shared file) and writes both,
 *              with a tiny length-prefixed header so they can be split
 *              apart again, as ONE region to node-local storage via
 *              tr_bake.c. One region because the BAKE file backend does not
 *              support writes to a non-zero region offset (confirmed
 *              against BAKE 0.6.4 directly): two separate regions would
 *              need two round trips for no benefit here anyway. The
 *              resulting descriptor is queued in fs->pending_spill for
 *              H5VL__stream_drain_spill() to complete later.
 *
 * Return:      Success:    0
 *              Failure:    -1 (fs->pending_spill unchanged; the caller,
 *                          H5VL__stream_apply_queue_policy(), falls back to
 *                          Block rather than silently lose the step)
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_spill_step(H5VL_stream_t *file_obj)
{
    H5VL_stream_file_state_t *fs           = file_obj->file_state;
    uint8_t                   *manifest_buf = NULL;
    uint8_t                   *payload_buf  = NULL;
    size_t                     manifest_len = 0;
    size_t                     payload_len  = 0;
    uint8_t                   *combined     = NULL;
    size_t                     combined_len;
    char                      *desc         = NULL;
    herr_t                     ret_value = 0;

    if (H5VL__stream_discard_step(file_obj) < 0)
        return -1;

    /* Lazily started on this file's first Spill eviction -- most steps of
     * most files never trigger Spill even with the policy set, so most
     * files never pay for a BAKE provider/target at all. */
    if (!fs->spill_bake && fs->transport)
        fs->spill_bake = vs_bake_start(vs_tr_get_mid(fs->transport), H5VL__stream_spill_dir(fs));
    if (!fs->spill_bake)
        return -1;

    /* Spill stores the bytes, so here the concatenated buffer IS the point. */
    if (H5VL__stream_build_manifest(fs, &manifest_buf, &manifest_len, &payload_buf, &payload_len, 1) < 0)
        return -1;

    /* [0..8): manifest_len, [8..16): payload_len, then manifest bytes, then
     * payload bytes -- an internal-only layout, never read back by anything
     * but H5VL__stream_drain_spill() on this same process. */
    combined_len = 16 + manifest_len + payload_len;
    if (NULL == (combined = (uint8_t *)malloc(combined_len))) {
        ret_value = -1;
        goto done;
    }
    {
        uint64_t mlen = (uint64_t)manifest_len, plen = (uint64_t)payload_len;

        memcpy(combined, &mlen, 8);
        memcpy(combined + 8, &plen, 8);
        memcpy(combined + 16, manifest_buf, manifest_len);
        memcpy(combined + 16 + manifest_len, payload_buf, payload_len);
    }

    if (!fs->spill_bake || vs_bake_spill_write(fs->spill_bake, combined, (uint64_t)combined_len, &desc) < 0) {
        ret_value = -1;
        goto done;
    }

    if (fs->n_pending_spill == fs->cap_pending_spill) {
        size_t                       new_cap = fs->cap_pending_spill ? fs->cap_pending_spill * 2 : 8;
        H5VL_stream_spill_entry_t *grown = (H5VL_stream_spill_entry_t *)realloc(
            fs->pending_spill, new_cap * sizeof(*fs->pending_spill));

        if (!grown) {
            ret_value = -1;
            goto done;
        }
        fs->pending_spill   = grown;
        fs->cap_pending_spill = new_cap;
    }
    fs->pending_spill[fs->n_pending_spill].physical_step = fs->physical_step;
    fs->pending_spill[fs->n_pending_spill].desc          = desc;
    fs->pending_spill[fs->n_pending_spill].size          = (uint64_t)combined_len;
    fs->n_pending_spill++;
    desc = NULL; /* ownership moved into pending_spill */

done:
    flatcc_builder_free(manifest_buf);
    free(payload_buf);
    free(combined);
    free(desc);

    return ret_value;
} /* end H5VL__stream_spill_step() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_drain_spill
 *
 * Purpose:     Complete the real replay -- H5Dcreate2()/H5Awrite() etc.,
 *              same as an un-spilled step would have gotten synchronously
 *              -- for every queued spill entry whose physical_step is now
 *              <= min_acked_step + reserve_slots, oldest first. Entries are
 *              always appended to fs->pending_spill in increasing
 *              physical_step order (each spill happens at the
 *              then-current, forward-only step counter), so the array is
 *              already sorted and the first entry still outside the window
 *              means every later one is too -- safe to stop there rather
 *              than scanning the rest.
 *
 *              pending_for_wiring is NULL for every drained entry (see
 *              H5VL__stream_replay_manifest()'s comment): safe because
 *              H5VL__stream_apply_queue_policy() never spills a step with
 *              an open placeholder in the first place.
 *
 * Return:      0 whether or not anything was drained; -1 only if a read or
 *              replay actually failed (the failing entry, and everything
 *              after it, stays queued for a later call to retry).
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_drain_spill(H5VL_stream_t *file_obj, uint64_t min_acked_step)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;
    size_t                     drained = 0;
    herr_t                     ret_value = 0;

    while (drained < fs->n_pending_spill) {
        H5VL_stream_spill_entry_t *e = &fs->pending_spill[drained];
        void                        *buf = NULL;

        if (e->physical_step > min_acked_step + fs->reserve_slots)
            break; /* still outside the window -- so is everything after it */

        if (vs_bake_spill_read(fs->spill_bake, e->desc, e->size, &buf) < 0) {
            ret_value = -1;
            break;
        }

        {
            uint64_t mlen, plen;

            if (e->size < 16) { /* corrupt/truncated -- cannot happen from our own writer, but do not trust blindly */
                free(buf);
                ret_value = -1;
                break;
            }
            memcpy(&mlen, buf, 8);
            memcpy(&plen, (const uint8_t *)buf + 8, 8);

            /* Verified, not just length-checked. These bytes came back from
             * BAKE -- durable storage outside this process's address space --
             * which is exactly the distinction the file header draws when it
             * says a manifest from durable storage gets the generated
             * verifier while a just-built buffer does not.
             * H5VL__stream_reader_index_one_step() already honors that rule;
             * this path did not, and handed unverified bytes straight to
             * vs_Step_as_root(). */
            if (e->size != 16 + mlen + plen ||
                vs_Step_verify_as_root((const uint8_t *)buf + 16, (size_t)mlen) != 0 ||
                H5VL__stream_replay_manifest(file_obj, (const uint8_t *)buf + 16, (size_t)mlen,
                                               (const uint8_t *)buf + 16 + mlen, NULL, 0) < 0) {
                free(buf);
                ret_value = -1;
                break;
            }
        }
        free(buf);

        vs_bake_spill_remove(fs->spill_bake, e->desc); /* best-effort -- not fatal to leave it */
        free(e->desc);
        drained++;
    }

    if (drained > 0) {
        memmove(fs->pending_spill, fs->pending_spill + drained,
                (fs->n_pending_spill - drained) * sizeof(*fs->pending_spill));
        fs->n_pending_spill -= drained;
    }

    return ret_value;
} /* end H5VL__stream_drain_spill() */
#endif /* VOL_STREAM_HAVE_BAKE */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_has_comm
 *
 * Purpose:     Whether this file is a parallel (MPI) writer, answerable
 *              without every caller having to spell out the H5_HAVE_PARALLEL
 *              guard. Always 0 in a serial HDF5 build.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_has_comm(H5VL_stream_file_state_t *fs)
{
#ifdef H5_HAVE_PARALLEL
    return fs->has_comm;
#else
    (void)fs;
    return 0;
#endif
} /* end H5VL__stream_has_comm() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_warn_once
 *
 * Purpose:     Push a diagnostic the first time a condition is hit on this
 *              file and stay quiet afterwards. For conditions that recur
 *              every step -- a policy degrading to another -- where saying it
 *              once is information and saying it a thousand times is noise.
 *-------------------------------------------------------------------------
 */
/* A non-fatal diagnostic for the caller. Buffered and pushed as the
 * callback's last action like any other frame (H5VL__stream_err_end()), so it
 * survives the connector's own HDF5 calls that follow it. */
static void
H5VL__stream_note(H5VL_stream_file_state_t *fs, hid_t minor, const char *msg)
{
    (void)fs;
    H5VL_STREAM_ERR(minor, msg);
} /* end H5VL__stream_note() */

static void
H5VL__stream_warn_once(H5VL_stream_file_state_t *fs, int *flag, hid_t minor, const char *msg)
{
    if (*flag)
        return;
    *flag = 1;
    H5VL__stream_note(fs, minor, msg);
} /* end H5VL__stream_warn_once() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_queue_lag_view
 *
 * Purpose:     How far behind the furthest-behind tracked reader is, as a
 *              value every rank of a parallel writer agrees on.
 *
 *              A reader subscribes and acks to exactly one writer rank -- the
 *              one it found by probing group members (see
 *              vs_tr_reader_ack_step()) -- so each rank's lag table covers a
 *              different, disjoint subset of readers.
 *              vs_tr_writer_min_acked_step() therefore answers a purely local
 *              question, and using it directly to drive a collective decision
 *              is wrong twice over: a rank with no tracked reader would see
 *              no pressure and replay while its peers blocked, and the
 *              "furthest behind reader" would be computed per rank rather
 *              than over the group.
 *
 *              The reduction is the obvious one. "Is anyone tracked at all"
 *              is a logical OR; the group's furthest-behind step is the MIN
 *              over the ranks that have one, with untracked ranks
 *              contributing UINT64_MAX so they do not drag the minimum down.
 *
 *              This is the piece M7 was missing, and the reason end_step()
 *              used to skip the whole queue-policy path for a parallel
 *              writer: without it, backpressure was available only to the
 *              serial case -- which is precisely the case that does not need
 *              it.
 *
 *              Only ever called from inside a VOL_STREAM_HAVE_MERCURY guard
 *              (H5VL__stream_apply_queue_policy(), below) -- tracked readers
 *              are inherently a transport concept, there is nothing to ack a
 *              step without one. Guarding the definition itself, not just
 *              the call sites, is what a no-transport build needs: fs->
 *              transport (referenced directly below) is itself only a
 *              member of H5VL_stream_file_state_t under this same guard, so
 *              an unguarded definition fails to compile on any configuration
 *              without Mercury -- every CI job except the transport-specific
 *              one, found by a real build failure there, not by inspection.
 *
 * Return:      1 with *out_min set if at least one reader is tracked anywhere
 *              in the communicator, 0 if none is (no pressure).
 *-------------------------------------------------------------------------
 */
#ifdef VOL_STREAM_HAVE_MERCURY
static int
H5VL__stream_queue_lag_view(H5VL_stream_file_state_t *fs, uint64_t *out_min)
{
    uint64_t local_min = UINT64_MAX;
    int      local_have;

    local_have = vs_tr_writer_min_acked_step(fs->transport, &local_min);
    if (!local_have)
        local_min = UINT64_MAX;

#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm) {
        unsigned long long send = (unsigned long long)local_min, recv = 0;
        int                have_send = local_have, have_recv = 0;

        if (MPI_SUCCESS !=
            MPI_Allreduce(&send, &recv, 1, MPI_UNSIGNED_LONG_LONG, MPI_MIN, fs->comm))
            return 0; /* cannot agree -- treat as no pressure rather than diverge */
        if (MPI_SUCCESS != MPI_Allreduce(&have_send, &have_recv, 1, MPI_INT, MPI_LOR, fs->comm))
            return 0;

        if (!have_recv)
            return 0;

        *out_min = (uint64_t)recv;
        return 1;
    }
#endif

    if (!local_have)
        return 0;

    *out_min = local_min;
    return 1;
} /* end H5VL__stream_queue_lag_view() */
#endif /* VOL_STREAM_HAVE_MERCURY */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_queue_agree_or
 *
 * Purpose:     Logical OR of a local predicate across the communicator, so a
 *              decision that must be unanimous actually is. Returns the local
 *              value unchanged for a serial writer.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_queue_agree_or(H5VL_stream_file_state_t *fs, int local)
{
#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm) {
        int global = 0;

        if (MPI_SUCCESS != MPI_Allreduce(&local, &global, 1, MPI_INT, MPI_LOR, fs->comm))
            return 1; /* cannot agree -- take the conservative branch everywhere */
        return global;
    }
#else
    (void)fs;
#endif
    return local;
} /* end H5VL__stream_queue_agree_or() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_queue_agree_and
 *
 * Purpose:     Logical AND of a local predicate across the communicator.
 *
 *              Used for exactly one thing, and it is load-bearing: deciding
 *              whether the queue-policy region runs at all. That region
 *              contains collectives, so every rank has to enter it or none
 *              can -- and the natural local test, "is a policy set and did
 *              this rank's transport come up", is not uniform.
 *              H5VL__stream_transport_start_writer() is explicitly
 *              best-effort and leaves fs->transport NULL on failure without
 *              failing the file open, so one rank losing its transport is a
 *              supported state. Branching on it per rank would leave that
 *              rank skipping an MPI_Allreduce its peers are already blocked
 *              in: a hang, not a wrong answer.
 *
 *              AND rather than OR because the conservative direction here is
 *              "no policy": a rank with no transport cannot evaluate reader
 *              lag at all, so the group cannot meaningfully apply
 *              backpressure and should fall through to the ordinary replay.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_queue_agree_and(H5VL_stream_file_state_t *fs, int local)
{
#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm) {
        int global = 0;

        if (MPI_SUCCESS != MPI_Allreduce(&local, &global, 1, MPI_INT, MPI_LAND, fs->comm))
            return 0; /* cannot agree -- no policy anywhere */
        return global;
    }
#else
    (void)fs;
#endif
    return local;
} /* end H5VL__stream_queue_agree_and() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_unlink_step
 *
 * Purpose:     Remove one committed step's "/step/<n>" group from the file.
 *
 *              Quiet-probe idiom (H5Eget_current_stack()/H5Eset_current_
 *              stack() around suppressed auto-printing), the same one
 *              H5VL__stream_reader_index_build() uses: a step that is
 *              already absent is not an error, and retention must never
 *              contribute frames to a stack describing a successful commit.
 *
 * Return:      void -- best-effort by contract.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_unlink_step(H5VL_stream_t *file_obj, uint64_t step)
{
    H5VL_loc_params_t          loc_params;
    H5VL_link_specific_args_t  largs;
    char                       path[48];
    H5E_auto2_t                old_func;
    void                      *old_data;
    hid_t                      err_id;

    snprintf(path, sizeof(path), "/step/%llu", (unsigned long long)step);

    memset(&loc_params, 0, sizeof(loc_params));
    loc_params.type                         = H5VL_OBJECT_BY_NAME;
    loc_params.obj_type                     = H5I_FILE;
    loc_params.loc_data.loc_by_name.name    = path;
    loc_params.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;

    memset(&largs, 0, sizeof(largs));
    largs.op_type = H5VL_LINK_DELETE;

    H5Eget_auto2(H5E_DEFAULT, &old_func, &old_data);
    H5Eset_auto2(H5E_DEFAULT, NULL, NULL);
    err_id = H5Eget_current_stack();
    (void)H5VLlink_specific(file_obj->under_object, &loc_params, file_obj->under_vol_id, &largs,
                             H5P_DATASET_XFER_DEFAULT, NULL);
    H5Eset_current_stack(err_id);
    H5Eset_auto2(H5E_DEFAULT, old_func, old_data);
} /* end H5VL__stream_unlink_step() */

/* Drop the oldest retained step: unlink it and advance the accounting. */
static void
H5VL__stream_retention_drop_oldest(H5VL_stream_t *file_obj)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;

    H5VL__stream_unlink_step(file_obj, fs->retain_floor);
    if (fs->n_retain > 1)
        memmove(&fs->retain_bytes[0], &fs->retain_bytes[1], (fs->n_retain - 1) * sizeof(fs->retain_bytes[0]));
    fs->n_retain--;
    fs->retain_floor++;
} /* end H5VL__stream_retention_drop_oldest() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_apply_retention
 *
 * Purpose:     Enforce H5Fset_stream_retention_policy()'s bounds after a
 *              step commits. A no-op unless the policy was set, so the
 *              default remains the unbounded history every other part of
 *              this connector assumes.
 *
 *              Called after the commit is complete and physical_step has
 *              advanced, so a failure here can never make the step just
 *              written unreachable.
 *
 *              The newest step is never trimmed, even by a max_bytes
 *              smaller than one step: dropping the step just committed
 *              would turn a retention bound into data loss at the head of
 *              the stream rather than the tail.
 *
 * Return:      void -- best-effort by contract.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_apply_retention(H5VL_stream_t *file_obj, uint64_t committed_bytes)
{
    H5VL_stream_file_state_t *fs = file_obj->file_state;

    if (!fs || !fs->retention_set || fs->is_reader)
        return;

    /* Record this step's payload bytes. A failure to grow the accounting
     * array costs a trim opportunity, never correctness, so it just
     * returns. */
    if (fs->n_retain == fs->cap_retain) {
        size_t    new_cap = fs->cap_retain ? fs->cap_retain * 2 : 16;
        uint64_t *grown   = (uint64_t *)realloc(fs->retain_bytes, new_cap * sizeof(*grown));

        if (NULL == grown)
            return;
        fs->retain_bytes = grown;
        fs->cap_retain   = new_cap;
    }
    fs->retain_bytes[fs->n_retain++] = committed_bytes;

    if (fs->retain_max_steps > 0)
        while (fs->n_retain > 1 && fs->n_retain > fs->retain_max_steps)
            H5VL__stream_retention_drop_oldest(file_obj);

    if (fs->retain_max_bytes > 0) {
        uint64_t total = 0;
        size_t   i;

        for (i = 0; i < fs->n_retain; i++)
            total += fs->retain_bytes[i];

        while (fs->n_retain > 1 && total > fs->retain_max_bytes) {
            total -= fs->retain_bytes[0];
            H5VL__stream_retention_drop_oldest(file_obj);
        }
    }
} /* end H5VL__stream_apply_retention() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_apply_queue_policy
 *
 * Purpose:     M7. Called from end_step() instead of calling
 *              H5VL__stream_replay_step() directly. With no policy set
 *              (fs->queue_policy_set == 0, the default) or no transport to
 *              check reader progress against, this reduces to exactly
 *              H5VL__stream_replay_step() -- M0-M6 behavior, unchanged.
 *
 *              Otherwise: first, best-effort drain whatever earlier spilled
 *              steps the currently-tracked reader has now caught up to
 *              (independent of what this step itself needs, so a spilled
 *              backlog clears as soon as it can rather than only when the
 *              *next* step also happens to be under pressure). Then decide
 *              this step's own fate: if the furthest-behind tracked reader
 *              (vs_tr_writer_min_acked_step() -- readers that only ever
 *              jump via H5Fbegin_logical_step() are never tracked, so a
 *              monitoring/latest-only reader never counts here) is more
 *              than reserve_slots steps behind the one about to commit,
 *              apply the configured policy; otherwise, same as no pressure
 *              at all, do the ordinary full replay.
 *
 *              A step with any placeholder object still open (an
 *              application holding a handle from dataset_create()/
 *              attr_create() across end_step(), see
 *              H5VL__stream_replay_manifest()'s pending_for_wiring comment)
 *              is never spilled or discarded, regardless of pressure or
 *              policy -- deferring that resolution past end_step() is a
 *              real generalization this increment does not attempt, so
 *              such a step always gets the full immediate replay.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_apply_queue_policy(H5VL_stream_t *file_obj)
{
    H5VL_stream_file_state_t *fs            = file_obj->file_state;
    int                       policy_active = 0;

#ifdef VOL_STREAM_HAVE_MERCURY
    policy_active = (fs->queue_policy_set && fs->transport) ? 1 : 0;
#endif

    /* Unanimous or not at all. Everything under policy_active below contains
     * collectives, and the local test is NOT uniform across ranks -- a rank
     * whose transport failed to start (a supported, best-effort outcome; see
     * H5VL__stream_transport_start_writer()) would otherwise skip an
     * MPI_Allreduce its peers are already blocked in. Reached by every rank
     * unconditionally, which is what makes it safe to gate on. */
    policy_active = H5VL__stream_queue_agree_and(fs, policy_active);

#ifdef VOL_STREAM_HAVE_MERCURY
    if (policy_active) {
        uint64_t min_acked = 0;
        int       have_lag;

#ifdef VOL_STREAM_HAVE_BAKE
        /* Serial writers only. Spill degrades to Block for a parallel writer
         * (see below), so a parallel file never has anything queued here --
         * and this test is per-rank, so entering the collective inside on
         * some ranks and not others would hang. */
        if (!H5VL__stream_has_comm(fs) && fs->n_pending_spill > 0) {
            uint64_t drain_to;

            if (!H5VL__stream_queue_lag_view(fs, &drain_to))
                drain_to = fs->physical_step; /* nothing tracked -- no pressure, drain everything */
            H5VL__stream_drain_spill(file_obj, drain_to);
        }
#endif

        have_lag = H5VL__stream_queue_lag_view(fs, &min_acked);

        if (have_lag && fs->physical_step > min_acked + fs->reserve_slots) {
            size_t i;
            int    has_open_placeholder = 0;

            for (i = 0; i < fs->n_pending; i++)
                if (fs->pending[i].owner_wrapper) {
                    has_open_placeholder = 1;
                    break;
                }

            /* Agreed across the communicator, not decided per rank: this
             * gates whether the step is spilled/discarded at all, and ranks
             * disagreeing would leave some replaying a step others dropped.
             * Any rank holding a placeholder forces everyone onto the full
             * immediate replay. */
            has_open_placeholder = H5VL__stream_queue_agree_or(fs, has_open_placeholder);

            if (!has_open_placeholder) {
                if (fs->queue_policy == H5VL_STREAM_QUEUE_DISCARD) {
                    /* H5Fend_step() still succeeds -- dropping is the policy
                     * working -- but the application is told, through a
                     * non-fatal frame on the error stack. The async request
                     * status enumeration has no "succeeded, but dropped"
                     * value to carry it instead. */
                    char msg[160];

                    snprintf(msg, sizeof(msg),
                             "queue policy Discard dropped step %llu: a tracked reader is more than %llu "
                             "step(s) behind",
                             (unsigned long long)fs->physical_step, (unsigned long long)fs->reserve_slots);
                    H5VL__stream_note(fs, H5VL_stream_err_step_g, msg);
                    return H5VL__stream_discard_step(file_obj);
                }

#ifdef VOL_STREAM_HAVE_BAKE
                /* Spill stays serial-only, deliberately. A spilled step is
                 * drained later by H5VL__stream_drain_spill(), which replays
                 * through H5VL__stream_replay_manifest() directly -- the
                 * serial path. A parallel writer's step does not go through
                 * that path at all: it needs the cross-rank aggregation in
                 * H5VL__stream_replay_step_parallel() (and, with
                 * VOL_STREAM_CONCENTRATION, the concentrator exchange), all
                 * of which happen inside the original end_step()'s collective
                 * window and cannot be reconstructed from one rank's stored
                 * bytes afterwards. Spilling here would therefore replay a
                 * heterogeneous step as if every rank had written the same
                 * objects -- silent data loss on drain rather than a visible
                 * failure now. Degrade to Block, which is correct for every
                 * topology, and say so once. */
                if (fs->queue_policy == H5VL_STREAM_QUEUE_SPILL && !H5VL__stream_has_comm(fs)) {
                    /* H5VL__stream_spill_step() lazily starts fs->spill_bake
                     * on its own on the very first call -- do not pre-check
                     * it here, or that first start never happens at all. */
                    if (H5VL__stream_spill_step(file_obj) == 0)
                        return 0;
                    /* Either BAKE never came up or the spill write itself
                     * failed -- fall through to Block rather than silently
                     * lose the step. */
                }
                else if (fs->queue_policy == H5VL_STREAM_QUEUE_SPILL)
                    H5VL__stream_warn_once(fs, &fs->warned_parallel_spill,
                                           H5VL_stream_err_transport_g,
                                           "Spill queue policy is not supported for a parallel writer "
                                           "(draining a spilled step cannot redo the cross-rank "
                                           "aggregation its replay needs) -- behaving as Block instead");
#else
                if (fs->queue_policy == H5VL_STREAM_QUEUE_SPILL)
                    return H5VL__stream_discard_step(file_obj); /* connector built without BAKE */
#endif
                /* Block: wait for the tracked reader to catch up. Bounded
                 * (~60s) so a genuine failure, not just slowness, cannot
                 * hang the writer forever -- Margo's progress engine runs
                 * independently of this thread, so the ack table keeps
                 * updating while it sleeps. */
                {
                    int iter;
                    int caught_up = 0;

                    for (iter = 0; iter < 600; iter++) {
                        uint64_t cur_min;

                        /* Collective every iteration, not just once before
                         * the loop. Each rank tracks only the readers that
                         * acked to *it*, so polling a local view would let
                         * ranks leave the loop at different iterations -- and
                         * the rank that left first would then enter the next
                         * collective (the replay itself) while the others were
                         * still sleeping here, which is a hang, not a
                         * performance problem. H5VL__stream_queue_lag_view()
                         * reduces, so every rank sees the same answer and
                         * breaks together. */
                        if (!H5VL__stream_queue_lag_view(fs, &cur_min)) {
                            caught_up = 1; /* reader departed -- nothing left to wait for */
                            break;
                        }
                        if (fs->physical_step <= cur_min + fs->reserve_slots) {
                            caught_up = 1;
                            break;
                        }
                        usleep(100000); /* 100ms */
                    }

                    /* Giving up and replaying anyway is the right behavior --
                     * the bound exists so a genuine reader failure cannot hang
                     * the writer forever -- but it used to be indistinguishable
                     * from the reader actually catching up. An application
                     * could not tell whether its backpressure policy was
                     * working, which is most of the reason to set one. */
                    if (!caught_up) {
                        char msg[192];

                        snprintf(msg, sizeof(msg),
                                 "Block queue policy timed out after 60s waiting for a tracked reader to "
                                 "reach within %llu steps of step %llu; committing anyway",
                                 (unsigned long long)fs->reserve_slots,
                                 (unsigned long long)fs->physical_step);
                        H5VL_STREAM_ERR(H5VL_stream_err_transport_g, msg);
                    }
                }
            }
        }
    }
#endif /* VOL_STREAM_HAVE_MERCURY */

    /* No pressure, or the policy declined to act: the ordinary full replay,
     * through whichever path this file's topology requires. */
#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm)
        return H5VL__stream_replay_step_parallel(file_obj);
#endif

    return H5VL__stream_replay_step(file_obj);
} /* end H5VL__stream_apply_queue_policy() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_init
 *
 * Purpose:     Initialize this VOL connector, performing any necessary
 *              operations for the connector that will apply to all containers
 *              accessed with the connector.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_register_op
 *
 * Purpose:     Register one namespaced optional operation, tolerating the
 *              case where it is already registered.
 *
 *              HDF5's dynamic-operation registry is global to the process
 *              and outlives any one registration of a connector, while this
 *              init callback runs on *every* registration. So a program that
 *              registers vol-stream, closes it, and registers it again --
 *              two independent components each doing the obvious thing, or
 *              simply one test exercising two scenarios in a row -- got
 *              "operation name already exists" from
 *              H5VLregister_opt_operation() and, through it, a failed
 *              H5VLregister_connector(). The connector was effectively
 *              single-use per process, which nothing documented and nothing
 *              caught, because every test until now registered exactly once.
 *
 *              Recovering the already-assigned value with
 *              H5VLfind_opt_operation() makes init idempotent, which is what
 *              a plugin's init has to be. Unregistering in term() instead
 *              would fix the sequential case but break the concurrent one --
 *              the first close would pull the operations out from under a
 *              registration still using them.
 *
 * Return:      0 on success, -1 on failure.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_register_op(const char *name, int *op_val)
{
    herr_t ret;

    H5E_BEGIN_TRY
    {
        ret = H5VLregister_opt_operation(H5VL_SUBCLS_FILE, name, op_val);
    }
    H5E_END_TRY

    if (ret >= 0)
        return 0;

    return (H5VLfind_opt_operation(H5VL_SUBCLS_FILE, name, op_val) < 0) ? -1 : 0;
} /* end H5VL__stream_register_op() */

static herr_t
H5VL_stream_init(hid_t vipl_id)
{
#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INIT\n");
#endif

    /* Shut compiler up about unused parameter */
    (void)vipl_id;

    /* Before anything that can fail, so its own failures are reportable. */
    H5VL__stream_init_error_class();

    /* Register the step operations.  H5VLregister_opt_operation() is public, so
     * a connector can define its own operations with no HDF5 library change.
     * The op values land in file-scope statics that the H5F* wrappers below and
     * the 'optional' callback both consult.
     */
    if (H5VL__stream_register_op(H5VL_STREAM_OP_BEGIN_STEP, &H5VL_stream_op_begin_step) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_END_STEP, &H5VL_stream_op_end_step) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_STEP_STATUS, &H5VL_stream_op_step_status) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_SUBSCRIBE, &H5VL_stream_op_subscribe) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_BEGIN_LOGICAL_STEP, &H5VL_stream_op_begin_logical_step) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_GET_LOGICAL_STEPS, &H5VL_stream_op_get_logical_steps) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_WAIT_STEP_READY, &H5VL_stream_op_wait_step_ready) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_SET_QUEUE_POLICY, &H5VL_stream_op_set_queue_policy) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_GET_SUBSCRIBED_DATA, &H5VL_stream_op_get_subscribed_data) <
        0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_SUBSCRIBE_PREDICATE, &H5VL_stream_op_subscribe_predicate) <
        0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_WAIT_SUBSCRIBERS, &H5VL_stream_op_wait_subscribers) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_GET_BYTES_PUSHED, &H5VL_stream_op_get_bytes_pushed) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_ACK_STEP, &H5VL_stream_op_ack_step) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_SET_RETENTION, &H5VL_stream_op_set_retention) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_SUBSCRIBE_TYPE, &H5VL_stream_op_subscribe_type) < 0)
        return -1;
    if (H5VL__stream_register_op(H5VL_STREAM_OP_GET_STREAM_SCHEMA, &H5VL_stream_op_get_stream_schema) < 0)
        return -1;

    return 0;
} /* end H5VL_stream_init() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_term
 *
 * Purpose:     Terminate this VOL connector, performing any necessary
 *              operations for the connector that release connector-wide
 *              resources (usually created / initialized with the 'init'
 *              callback).
 *
 * Return:      Success:    0
 *              Failure:    (Can't fail)
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_term(void)
{
#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM TERM\n");
#endif

    /* The cached connector ID is this connector's, and it is gone now.
     * H5VL_stream_register() re-validates with H5Iget_type() before trusting
     * it, so leaving it stale worked -- but that made the invariant live in
     * the reader rather than here. The error class and the registered
     * optional operations deliberately stay: both are process-global
     * registries that outlive one registration, and tearing them down here
     * would break a concurrent registration still using them (see
     * H5VL__stream_register_op()'s comment). */
    H5VL_STREAM_g = H5I_INVALID_HID;

    return 0;
} /* end H5VL_stream_term() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_info_copy
 *
 * Purpose:     Duplicate the connector's info object.
 *
 * Returns:     Success:    New connector info object
 *              Failure:    NULL
 *
 *---------------------------------------------------------------------------
 */
static void *
H5VL_stream_info_copy(const void *_info)
{
    const H5VL_stream_info_t *info = (const H5VL_stream_info_t *)_info;
    H5VL_stream_info_t       *new_info;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INFO Copy\n");
#endif

    /* Make sure the underneath VOL of this vol-stream is specified */
    if (!info) {
        printf("\nH5VLstream.c line %d in %s: info for vol-stream can't be null\n", __LINE__,
               __func__);
        return NULL;
    }

    if (H5Iis_valid(info->under_vol_id) <= 0) {
        printf("\nH5VLstream.c line %d in %s: not a valid underneath VOL ID for vol-stream\n",
               __LINE__, __func__);
        return NULL;
    }

    /* Allocate new VOL info struct for the pass through connector */
    new_info = (H5VL_stream_info_t *)calloc(1, sizeof(H5VL_stream_info_t));

    /* Increment reference count on underlying VOL ID, and copy the VOL info */
    new_info->under_vol_id = info->under_vol_id;

    H5Iinc_ref(new_info->under_vol_id);

    if (info->under_vol_info)
        H5VLcopy_connector_info(new_info->under_vol_id, &(new_info->under_vol_info), info->under_vol_info);
    H5VL__stream_config_copy(&new_info->config, &info->config);

    return new_info;
} /* end H5VL_stream_info_copy() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_info_cmp
 *
 * Purpose:     Compare two of the connector's info objects, setting *cmp_value,
 *              following the same rules as strcmp().
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_info_cmp(int *cmp_value, const void *_info1, const void *_info2)
{
    const H5VL_stream_info_t *info1 = (const H5VL_stream_info_t *)_info1;
    const H5VL_stream_info_t *info2 = (const H5VL_stream_info_t *)_info2;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INFO Compare\n");
#endif

    /* Sanity checks */
    assert(info1);
    assert(info2);

    /* Initialize comparison value */
    *cmp_value = 0;

    /* Compare under VOL connector classes */
    H5VLcmp_connector_cls(cmp_value, info1->under_vol_id, info2->under_vol_id);
    if (*cmp_value != 0)
        return 0;

    /* Compare under VOL connector info objects */
    H5VLcmp_connector_info(cmp_value, info1->under_vol_id, info1->under_vol_info, info2->under_vol_info);
    if (*cmp_value != 0)
        return 0;

    /* And the per-file settings: two FAPLs that differ only there must not
     * be treated as the same file access. */
    {
        const H5VL_stream_config_t *a = &info1->config, *b = &info2->config;

        if (a->version != b->version)
            *cmp_value = a->version < b->version ? -1 : 1;
        else if ((*cmp_value = H5VL__stream_strcmp_null(a->na, b->na)) != 0 ||
                 (*cmp_value = H5VL__stream_strcmp_null(a->spill_dir, b->spill_dir)) != 0)
            ;
        else if (a->stage_payload != b->stage_payload)
            *cmp_value = a->stage_payload < b->stage_payload ? -1 : 1;
        else if (a->max_pending_bytes != b->max_pending_bytes)
            *cmp_value = a->max_pending_bytes < b->max_pending_bytes ? -1 : 1;
        else if (a->concentration != b->concentration)
            *cmp_value = a->concentration < b->concentration ? -1 : 1;
        else if (a->bulk_threshold != b->bulk_threshold)
            *cmp_value = a->bulk_threshold < b->bulk_threshold ? -1 : 1;
        else if (a->overlay != b->overlay)
            *cmp_value = a->overlay < b->overlay ? -1 : 1;
        else if (a->step_boundary != b->step_boundary)
            *cmp_value = a->step_boundary < b->step_boundary ? -1 : 1;
    }

    return 0;
} /* end H5VL_stream_info_cmp() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_info_free
 *
 * Purpose:     Release an info object for the connector.
 *
 * Note:	Take care to preserve the current HDF5 error stack
 *		when calling HDF5 API calls.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_info_free(void *_info)
{
    H5VL_stream_info_t *info = (H5VL_stream_info_t *)_info;
    hid_t                     err_id;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INFO Free\n");
#endif

    err_id = H5Eget_current_stack();

    /* Release underlying VOL ID and info */
    if (info->under_vol_info)
        H5VLfree_connector_info(info->under_vol_id, info->under_vol_info);
    H5Idec_ref(info->under_vol_id);

    H5Eset_current_stack(err_id);

    H5VL__stream_config_free(&info->config);

    /* Free pass through info object itself */
    free(info);

    return 0;
} /* end H5VL_stream_info_free() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_info_to_str
 *
 * Purpose:     Serialize an info object for this connector into a string
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_info_to_str(const void *_info, char **str)
{
    const H5VL_stream_info_t *info              = (const H5VL_stream_info_t *)_info;
    H5VL_class_value_t              under_value       = (H5VL_class_value_t)-1;
    char                           *under_vol_string  = NULL;
    size_t                          under_vol_str_len = 0;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INFO To String\n");
#endif

    /* Get value and string for underlying VOL connector */
    H5VLget_value(info->under_vol_id, &under_value);
    H5VLconnector_info_to_str(info->under_vol_info, info->under_vol_id, &under_vol_string);

    /* Determine length of underlying VOL info string */
    if (under_vol_string)
        under_vol_str_len = strlen(under_vol_string);

    /* Allocate space for our info: the under-connector part, then any
     * per-file settings as ;key=value pairs (the keys str_to_info reads). */
    {
        const H5VL_stream_config_t *c = &info->config;
        size_t strSize = 32 + under_vol_str_len + 256 + (c->na ? strlen(c->na) : 0) +
                         (c->spill_dir ? strlen(c->spill_dir) : 0);
        size_t len;

        *str = (char *)H5allocate_memory(strSize, (bool)0);
        assert(*str);

        len = (size_t)snprintf(*str, strSize, "under_vol=%u;under_info={%s}", (unsigned)under_value,
                               (under_vol_string ? under_vol_string : ""));
        if (c->version > 0) {
            if (c->na)
                len += (size_t)snprintf(*str + len, strSize - len, ";na=%s", c->na);
            if (c->stage_payload >= 0)
                len += (size_t)snprintf(*str + len, strSize - len, ";stage_payload=%d", c->stage_payload);
            if (c->max_pending_bytes > 0)
                len += (size_t)snprintf(*str + len, strSize - len, ";max_pending_bytes=%llu",
                                        (unsigned long long)c->max_pending_bytes);
            if (c->spill_dir)
                len += (size_t)snprintf(*str + len, strSize - len, ";spill_dir=%s", c->spill_dir);
            if (c->concentration > 1)
                len += (size_t)snprintf(*str + len, strSize - len, ";concentration=%u", c->concentration);
            if (c->bulk_threshold >= 0)
                len += (size_t)snprintf(*str + len, strSize - len, ";bulk_threshold=%lld",
                                        (long long)c->bulk_threshold);
            if (c->overlay >= 0)
                len += (size_t)snprintf(*str + len, strSize - len, ";overlay=%d", c->overlay);
            if (c->step_boundary >= 0)
                snprintf(*str + len, strSize - len, ";step_boundary=%s",
                         H5VL__stream_step_boundary_name(c->step_boundary));
        }
    }
    H5free_memory(under_vol_string);

    return 0;
} /* end H5VL_stream_info_to_str() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_str_to_info
 *
 * Purpose:     Deserialize a string into an info object for this connector.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_str_to_info(const char *str, void **_info)
{
    H5VL_stream_info_t *info;
    unsigned                  under_vol_value;
    const char               *under_vol_info_start, *under_vol_info_end;
    hid_t                     under_vol_id;
    void                     *under_vol_info = NULL;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INFO String To Info\n");
#endif

    /* Retrieve the underlying VOL connector value and info */
    if (sscanf(str, "under_vol=%u;", &under_vol_value) != 1)
        return -1;
    under_vol_id         = H5VLregister_connector_by_value((H5VL_class_value_t)under_vol_value, H5P_DEFAULT);
    under_vol_info_start = strchr(str, '{');
    under_vol_info_end   = strrchr(str, '}');
    assert(under_vol_info_end > under_vol_info_start);
    if (under_vol_info_end != (under_vol_info_start + 1)) {
        char *under_vol_info_str;

        /* The text between the braces, and its terminator: exactly
         * (end - start) bytes. The terminator used to be written one past
         * the end of this buffer. */
        under_vol_info_str = (char *)malloc((size_t)(under_vol_info_end - under_vol_info_start));
        memcpy(under_vol_info_str, under_vol_info_start + 1,
               (size_t)((under_vol_info_end - under_vol_info_start) - 1));
        under_vol_info_str[(under_vol_info_end - under_vol_info_start) - 1] = '\0';

        H5VLconnector_str_to_info(under_vol_info_str, under_vol_id, &under_vol_info);

        free(under_vol_info_str);
    } /* end else */

    /* Allocate new vol-stream connector info and set its fields */
    info                 = (H5VL_stream_info_t *)calloc(1, sizeof(H5VL_stream_info_t));
    info->under_vol_id   = under_vol_id;
    info->under_vol_info = under_vol_info;

    /* Per-file settings after the under-connector part: ;key=value pairs, the
     * keys H5VL_stream_info_to_str() writes. An unknown key fails the parse
     * rather than being ignored, so a misspelled setting is not silently
     * dropped. */
    H5VL_stream_config_init(&info->config);
    info->config.version = 0;
    if (under_vol_info_end && under_vol_info_end[1] != '\0') {
        char *rest = strdup(under_vol_info_end + 1), *save = NULL, *tok;
        int   bad  = (rest == NULL);

        for (tok = rest ? strtok_r(rest, ";", &save) : NULL; tok && !bad; tok = strtok_r(NULL, ";", &save)) {
            char *eq = strchr(tok, '=');

            if (!eq) {
                bad = 1;
                break;
            }
            *eq++                = '\0';
            info->config.version = H5VL_STREAM_CONFIG_VERSION;
            if (!strcmp(tok, "na"))
                info->config.na = strdup(eq);
            else if (!strcmp(tok, "stage_payload"))
                info->config.stage_payload = atoi(eq);
            else if (!strcmp(tok, "max_pending_bytes"))
                info->config.max_pending_bytes = (uint64_t)strtoull(eq, NULL, 10);
            else if (!strcmp(tok, "spill_dir"))
                info->config.spill_dir = strdup(eq);
            else if (!strcmp(tok, "concentration"))
                info->config.concentration = (unsigned)strtoul(eq, NULL, 10);
            else if (!strcmp(tok, "bulk_threshold"))
                info->config.bulk_threshold = (int64_t)strtoll(eq, NULL, 10);
            else if (!strcmp(tok, "overlay"))
                info->config.overlay = atoi(eq);
            else if (!strcmp(tok, "step_boundary")) {
                if ((info->config.step_boundary = H5VL__stream_step_boundary_parse(eq)) < 0)
                    bad = 1;
            }
            else
                bad = 1;
        }
        free(rest);
        if (bad) {
            H5VL_stream_info_free(info);
            return -1;
        }
    }

    /* Set return value */
    *_info = info;

    return 0;
} /* end H5VL_stream_str_to_info() */

/*-------------------------------------------------------------------------
 * The native stand-in for a dataset created in an open step -- see
 * H5VL_stream_get_object(). One per process: a scalar dataset in an
 * in-memory native file (core driver, no backing store), created on first
 * use and closed as the library shuts down (H5atclose(), which runs before
 * open files are torn down). It is never read or written; it only has to be
 * a valid native dataset that belongs to no stream file.
 *-------------------------------------------------------------------------
 */
static hid_t H5VL_stream_standin_file_g = H5I_INVALID_HID;
static hid_t H5VL_stream_standin_dset_g = H5I_INVALID_HID;
static void *H5VL_stream_standin_obj_g  = NULL; /* the native H5D_t behind standin_dset_g */

/* An open dataset ID other than the stand-in's own that resolves to the
 * stand-in: a placeholder the application never closed. */
static herr_t
H5VL__stream_standin_user(hid_t id, void *udata)
{
    if (id != H5VL_stream_standin_dset_g && H5VLobject(id) == H5VL_stream_standin_obj_g) {
        *(int *)udata = 1;
        return 1; /* stop */
    }
    return 0;
} /* end H5VL__stream_standin_user() */

static void
H5VL__stream_standin_close(void *ctx)
{
    int in_use = 0;

    (void)ctx;
    /* A placeholder still open -- a writer that exits mid-step without
     * closing a dataset it created -- would crash this: closing the stand-in's
     * file walks every open dataset ID, the placeholder among them, and its
     * stand-in would be gone. Leave both to the library's own teardown, which
     * closes dataset IDs before files, so no file close walks a placeholder. */
    if (H5VL_stream_standin_obj_g) {
        H5E_BEGIN_TRY
        {
            H5Iiterate(H5I_DATASET, H5VL__stream_standin_user, &in_use);
        }
        H5E_END_TRY
        if (in_use)
            return;
    }
    H5VL_stream_standin_obj_g = NULL;
    if (H5VL_stream_standin_dset_g >= 0)
        H5Dclose(H5VL_stream_standin_dset_g);
    if (H5VL_stream_standin_file_g >= 0)
        H5Fclose(H5VL_stream_standin_file_g);
    H5VL_stream_standin_dset_g = H5VL_stream_standin_file_g = H5I_INVALID_HID;
} /* end H5VL__stream_standin_close() */

/* Made where it is safe to create a file -- a dataset placeholder's creation
 * -- never inside H5VL_stream_get_object(), which runs during HDF5's walk of
 * its ID lists. Plain public calls, with the native connector named on the
 * FAPL so HDF5_VOL_CONNECTOR cannot route the stand-in back through this
 * connector. */
static void
H5VL__stream_standin_dataset(void)
{
    hid_t fapl = H5I_INVALID_HID, native = H5I_INVALID_HID, space = H5I_INVALID_HID;

    if (H5VL_stream_standin_obj_g)
        return;

    if ((native = H5VLget_connector_id_by_name("native")) < 0 || (fapl = H5Pcreate(H5P_FILE_ACCESS)) < 0 ||
        H5Pset_fapl_core(fapl, 4096, false) < 0 || H5Pset_vol(fapl, native, NULL) < 0)
        goto done;
    if ((H5VL_stream_standin_file_g =
             H5Fcreate("vol-stream-standin", H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) < 0 ||
        (space = H5Screate(H5S_SCALAR)) < 0 ||
        (H5VL_stream_standin_dset_g = H5Dcreate2(H5VL_stream_standin_file_g, "standin", H5T_NATIVE_INT, space,
                                                 H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0 ||
        NULL == (H5VL_stream_standin_obj_g = H5VLobject(H5VL_stream_standin_dset_g))) {
        H5VL__stream_standin_close(NULL);
        goto done;
    }
    H5atclose(H5VL__stream_standin_close, NULL);

done:
    if (space >= 0)
        H5Sclose(space);
    if (fapl >= 0)
        H5Pclose(fapl);
    if (native >= 0)
        H5VLclose(native);
} /* end H5VL__stream_standin_dataset() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_get_object
 *
 * Purpose:     Retrieve the 'data' for a VOL object.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static void *
H5VL_stream_get_object(const void *obj)
{
    const H5VL_stream_t *o = (const H5VL_stream_t *)obj;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM Get object\n");
#endif

    /* A dataset created in the open step has no native object until the
     * step commits. HDF5 asks for one anyway whenever it walks the open
     * dataset IDs -- the flush that closing a file or another handle to it
     * runs, H5D__flush_all_cb() -- and dereferences whatever it gets, so
     * NULL crashed it. It gets a stand-in instead: a real dataset in a
     * private in-memory file, which that walk skips because it belongs to a
     * different file. */
    if (!o->under_object && o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER && o->is_dataset)
        /* Only read here, never created: this runs inside HDF5's walk of
         * the ID lists, where creating a file would re-enter it. The
         * placeholder's creation made it (H5VL__stream_standin_dataset()). */
        return H5VL_stream_standin_obj_g;

    return H5VLget_object(o->under_object, o->under_vol_id);
} /* end H5VL_stream_get_object() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_get_wrap_ctx
 *
 * Purpose:     Retrieve a "wrapper context" for an object
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_get_wrap_ctx(const void *obj, void **wrap_ctx)
{
    const H5VL_stream_t    *o = (const H5VL_stream_t *)obj;
    H5VL_stream_wrap_ctx_t *new_wrap_ctx;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM WRAP CTX Get\n");
#endif

    /* Allocate new VOL object wrapping context for the pass through connector */
    new_wrap_ctx = (H5VL_stream_wrap_ctx_t *)calloc(1, sizeof(H5VL_stream_wrap_ctx_t));

    /* M4: a deferred write/attr-write request has no under_object/
     * under_vol_id (deliberately -- see H5VL__stream_make_deferred_request()'s
     * comment). H5VL_set_vol_wrapper() calls get_wrap_ctx() on every object
     * core VOL dispatch touches, including a request handed to H5ESwait(),
     * so this needs a defined answer rather than an invalid-ID error from
     * incref'ing under_vol_id == 0. Return an empty context instead (both
     * fields left at their calloc() default): nothing legal to do with a
     * deferred request ever calls wrap_object() on it, so it is never
     * actually used -- it only needs to exist and free cleanly, which
     * H5VL_stream_free_wrap_ctx()'s under_vol_id > 0 guard arranges. */
    if (o->obj_state == H5VL_STREAM_OBJ_DEFERRED_REQUEST) {
        *wrap_ctx = new_wrap_ctx;
        return 0;
    }

    /* Increment reference count on underlying VOL ID, and copy the VOL info */
    new_wrap_ctx->under_vol_id = o->under_vol_id;

    H5Iinc_ref(new_wrap_ctx->under_vol_id);

    H5VLget_wrap_ctx(o->under_object, o->under_vol_id, &new_wrap_ctx->under_wrap_ctx);

    /* Set wrap context to return */
    *wrap_ctx = new_wrap_ctx;

    return 0;
} /* end H5VL_stream_get_wrap_ctx() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_wrap_object
 *
 * Purpose:     Use a "wrapper context" to wrap a data object
 *
 * Return:      Success:    Pointer to wrapped object
 *              Failure:    NULL
 *
 *---------------------------------------------------------------------------
 */
static void *
H5VL_stream_wrap_object(void *obj, H5I_type_t obj_type, void *_wrap_ctx)
{
    H5VL_stream_wrap_ctx_t *wrap_ctx = (H5VL_stream_wrap_ctx_t *)_wrap_ctx;
    H5VL_stream_t          *new_obj;
    void                         *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM WRAP Object\n");
#endif

    /* Wrap the object with the underlying VOL */
    under = H5VLwrap_object(obj, obj_type, wrap_ctx->under_vol_id, wrap_ctx->under_wrap_ctx);
    if (under)
        new_obj = H5VL_stream_new_obj(under, wrap_ctx->under_vol_id);
    else
        new_obj = NULL;

    return new_obj;
} /* end H5VL_stream_wrap_object() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_unwrap_object
 *
 * Purpose:     Unwrap a wrapped object, discarding the wrapper, but returning
 *		underlying object.
 *
 * Return:      Success:    Pointer to unwrapped object
 *              Failure:    NULL
 *
 *---------------------------------------------------------------------------
 */
static void *
H5VL_stream_unwrap_object(void *obj)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM UNWRAP Object\n");
#endif

    /* Unrap the object with the underlying VOL */
    under = H5VLunwrap_object(o->under_object, o->under_vol_id);

    if (under)
        H5VL_stream_free_obj(o);

    return under;
} /* end H5VL_stream_unwrap_object() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_free_wrap_ctx
 *
 * Purpose:     Release a "wrapper context" for an object
 *
 * Note:	Take care to preserve the current HDF5 error stack
 *		when calling HDF5 API calls.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_free_wrap_ctx(void *_wrap_ctx)
{
    H5VL_stream_wrap_ctx_t *wrap_ctx = (H5VL_stream_wrap_ctx_t *)_wrap_ctx;
    hid_t                         err_id;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM WRAP CTX Free\n");
#endif

    err_id = H5Eget_current_stack();

    /* Release underlying VOL ID and wrap context. under_vol_id stays 0 (its
     * calloc() default, never a real registered ID) only for the empty
     * context H5VL_stream_get_wrap_ctx() returns for a deferred write/
     * attr-write request (see that function's M4 comment) -- skip the
     * matching decref there, since no incref was ever taken for it. */
    if (wrap_ctx->under_wrap_ctx)
        H5VLfree_wrap_ctx(wrap_ctx->under_wrap_ctx, wrap_ctx->under_vol_id);
    if (wrap_ctx->under_vol_id > 0)
        H5Idec_ref(wrap_ctx->under_vol_id);

    H5Eset_current_stack(err_id);

    /* Free pass through wrap context object itself */
    free(wrap_ctx);

    return 0;
} /* end H5VL_stream_free_wrap_ctx() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_create
 *
 * Purpose:     Creates an attribute on an object.
 *
 * Return:      Success:    Pointer to attribute object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_attr_create_impl(void *obj, const H5VL_loc_params_t *loc_params, const char *name, hid_t type_id,
                              hid_t space_id, hid_t acpl_id, hid_t aapl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *attr;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Create\n");
#endif

    /* M2: while a step is open, defer onto the pending manifest instead of
     * touching the real file -- mirrors H5VL_stream_dataset_create(). The
     * manifest path uses '@' to separate an attribute from the object
     * namespace (e.g. "/data@units"); since H5Awrite always overwrites an
     * attribute atomically, there is exactly one Attr entry per attribute,
     * mutated in place by attr_write() rather than appended to.
     *
     * Capture is allowed whenever the parent's path is resolvable (BY_SELF),
     * whether that parent is itself a placeholder created this step, the
     * file root, or a plain live group. Attaching a *new* attribute to a
     * dataset that was replayed in an *earlier* step has no clean answer
     * without a versioning scheme this schema does not have yet, and is left
     * for M3.
     */
    if (o->file_state && o->file_state->step_state == H5F_STEP_IN_STEP && o->path &&
        loc_params->type == H5VL_OBJECT_BY_SELF) {
        H5VL_stream_pending_entry_t entry;
        char                             *path;
        size_t                             idx;

        if (NULL == (path = H5VL__stream_attr_path(o->path, name)))
            return NULL;

        memset(&entry, 0, sizeof(entry));
        entry.kind     = vs_Kind_Attr;
        entry.path     = path;
        entry.type_id  = H5Tcopy(type_id);
        entry.space_id = H5Scopy(space_id);
        entry.dcpl_id  = H5Pcopy(acpl_id);
        entry.dapl_id  = H5I_INVALID_HID;
        if (entry.type_id < 0 || entry.space_id < 0 || entry.dcpl_id < 0) {
            H5VL__stream_pending_entry_clear(&entry);
            return NULL;
        }

        if ((idx = H5VL__stream_pending_append(o->file_state, &entry)) == (size_t)-1) {
            H5VL__stream_pending_entry_clear(&entry);
            return NULL;
        }

        if (NULL == (attr = H5VL_stream_new_obj(NULL, o->under_vol_id)))
            return NULL;
        attr->file_state = o->file_state;
        H5VL__stream_file_state_incref(o->file_state);
        attr->path                                = strdup(entry.path);
        attr->obj_state                           = H5VL_STREAM_OBJ_PLACEHOLDER;
        attr->pending_index                       = idx;
        o->file_state->pending[idx].owner_wrapper = attr;

        return (void *)attr;
    }

    under = H5VLattr_create(o->under_object, loc_params, o->under_vol_id, name, type_id, space_id, acpl_id,
                            aapl_id, dxpl_id, req);
    if (under) {
        /* A group or root attribute written outside a step -- NeXus's
         * NX_class, @signal and @default, set up before acquisition -- goes
         * into the next step too, so subscribers and /step/<n>/ carry it. */
        H5VL__stream_note_group_attr(o, loc_params, name);
        attr = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state, NULL, NULL);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        attr = NULL;

    return (void *)attr;
} /* end H5VL__stream_attr_create_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static void *
H5VL_stream_attr_create(void *obj, const H5VL_loc_params_t *loc_params, const char *name, hid_t type_id,
                              hid_t space_id, hid_t acpl_id, hid_t aapl_id, hid_t dxpl_id, void **req)
{
    void * ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_attr_create_impl(obj, loc_params, name, type_id, space_id, acpl_id, aapl_id, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_attr_create() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_open
 *
 * Purpose:     Opens an attribute on an object.
 *
 * Return:      Success:    Pointer to attribute object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_attr_open_impl(void *obj, const H5VL_loc_params_t *loc_params, const char *name, hid_t aapl_id,
                            hid_t dxpl_id, void **req)
{
    H5VL_stream_t *attr;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Open\n");
#endif

    /* M3: same resolve-to-the-right-step logic as dataset_open(), via the
     * "@"-joined attribute path convention -- see
     * H5VL__stream_reader_open_attr(). */
    if (o->file_state && o->file_state->step_state == H5F_STEP_READING && o->path &&
        loc_params->type == H5VL_OBJECT_BY_SELF)
        return H5VL__stream_reader_open_attr(o, name, aapl_id, dxpl_id, req);

    under = H5VLattr_open(o->under_object, loc_params, o->under_vol_id, name, aapl_id, dxpl_id, req);
    if (under) {
        attr = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state, NULL, NULL);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        attr = NULL;

    return (void *)attr;
} /* end H5VL__stream_attr_open_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static void *
H5VL_stream_attr_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name, hid_t aapl_id,
                            hid_t dxpl_id, void **req)
{
    void * ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_attr_open_impl(obj, loc_params, name, aapl_id, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_attr_open() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_read
 *
 * Purpose:     Reads data from attribute.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_attr_read(void *attr, hid_t mem_type_id, void *buf, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)attr;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Read\n");
#endif

    /* M2: reads are not legal during IN_STEP for a writer -- see the same
     * note in H5VL_stream_dataset_read(). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER)
        return -1;

    ret_value = H5VLattr_read(o->under_object, o->under_vol_id, mem_type_id, buf, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_attr_read() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_write
 *
 * Purpose:     Writes data to attribute.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static int H5VL__stream_dset_capture(H5VL_stream_t *o);

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_step_attr_index
 *
 * Purpose:     Index of the pending Attr entry a write to attribute o
 *              belongs to, creating one if this step has none.
 *
 *              The attribute counterpart of H5VL__stream_step_create_index().
 *              A placeholder already knows its own entry. A live attribute
 *              -- one whose creating step has been replayed, written again
 *              through the same handle in a later step -- does not, and used
 *              to fall through to the under connector: the write never
 *              entered a manifest (no push, nothing in /step/<n>/) and landed
 *              on the earlier step's copy, rewriting committed history. That
 *              is the dataset bug test/t_step_rewrite.c pins, left open for
 *              attributes. The step gets an entry synthesized from the
 *              attribute's real type, dataspace and ACPL, read back through
 *              the under connector, so its replayed copy matches the original.
 *
 *              owner_wrapper stays NULL: o keeps its own live under object,
 *              and replay closes the copy it makes for this step.
 *
 * Return:      0 on success (*out_index set), -1 on failure.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_step_attr_index(H5VL_stream_t *o, size_t *out_index)
{
    H5VL_stream_file_state_t   *fs = o->file_state;
    H5VL_stream_pending_entry_t ae;
    H5VL_attr_get_args_t        gargs;
    size_t                      k, idx;

    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER) {
        *out_index = o->pending_index;
        return 0;
    }

    /* One entry per attribute per step, as for a placeholder: H5Awrite
     * overwrites atomically, so a second write in the step replaces it. */
    for (k = 0; k < fs->n_pending; k++)
        if (fs->pending[k].kind == vs_Kind_Attr && fs->pending[k].path &&
            strcmp(fs->pending[k].path, o->path) == 0) {
            *out_index = k;
            return 0;
        }

    memset(&ae, 0, sizeof(ae));
    ae.kind     = vs_Kind_Attr;
    ae.type_id  = H5I_INVALID_HID;
    ae.space_id = H5I_INVALID_HID;
    ae.dcpl_id  = H5I_INVALID_HID;
    ae.dapl_id  = H5I_INVALID_HID;

    memset(&gargs, 0, sizeof(gargs));
    gargs.op_type = H5VL_ATTR_GET_TYPE;
    if (H5VLattr_get(o->under_object, o->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
        return -1;
    ae.type_id = gargs.args.get_type.type_id;

    memset(&gargs, 0, sizeof(gargs));
    gargs.op_type = H5VL_ATTR_GET_SPACE;
    if (H5VLattr_get(o->under_object, o->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0) {
        H5VL__stream_pending_entry_clear(&ae);
        return -1;
    }
    ae.space_id = gargs.args.get_space.space_id;

    memset(&gargs, 0, sizeof(gargs));
    gargs.op_type = H5VL_ATTR_GET_ACPL;
    if (H5VLattr_get(o->under_object, o->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0) {
        H5VL__stream_pending_entry_clear(&ae);
        return -1;
    }
    ae.dcpl_id = gargs.args.get_acpl.acpl_id;

    if (NULL == (ae.path = strdup(o->path))) {
        H5VL__stream_pending_entry_clear(&ae);
        return -1;
    }
    if ((idx = H5VL__stream_pending_append(fs, &ae)) == (size_t)-1) {
        H5VL__stream_pending_entry_clear(&ae);
        return -1;
    }
    *out_index = idx;
    return 0;
} /* end H5VL__stream_step_attr_index() */

/*-------------------------------------------------------------------------
 * Group and root attributes written outside a step.
 *
 * An attribute created while no step is open passes straight through to the
 * live object, which keeps an unbracketed write byte-identical to plain
 * HDF5. For a dataset that is all there is to it. For a group it left the
 * attribute out of the stream: no manifest carried it, so no subscriber saw
 * it and no /step/<n>/ group had it -- and that is where a NeXus writer puts
 * NX_class, @signal, @axes and @default, before its first step. So its path
 * is noted here, and H5Fend_step() reads the attribute's current value back
 * from the live object into the committing step, unless the step wrote it
 * itself. Serial writers only: a parallel writer's out-of-step writes are
 * collective, and folding them would need every rank to agree.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_note_group_attr(const H5VL_stream_t *o, const H5VL_loc_params_t *loc_params, const char *name)
{
    H5VL_stream_file_state_t *fs = o->file_state;
    char                     *path;
    size_t                    k;

    if (!fs || fs->is_reader || fs->step_state == H5F_STEP_IN_STEP || !o->path ||
        loc_params->type != H5VL_OBJECT_BY_SELF ||
        (loc_params->obj_type != H5I_GROUP && loc_params->obj_type != H5I_FILE))
        return;
#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm)
        return;
#endif
    if (NULL == (path = H5VL__stream_attr_path(o->path, name)))
        return;
    for (k = 0; k < fs->n_group_attrs; k++)
        if (!strcmp(fs->group_attrs[k], path)) {
            free(path);
            return;
        }
    if (fs->n_group_attrs == fs->cap_group_attrs) {
        size_t cap   = fs->cap_group_attrs ? fs->cap_group_attrs * 2 : 8;
        char **grown = (char **)realloc(fs->group_attrs, cap * sizeof(*grown));

        if (!grown) {
            free(path);
            return;
        }
        fs->group_attrs     = grown;
        fs->cap_group_attrs = cap;
    }
    fs->group_attrs[fs->n_group_attrs++] = path;
} /* end H5VL__stream_note_group_attr() */

/* Called by H5Fend_step() before it commits: the noted attributes, as they
 * are now, become Attr entries of this step. Best effort -- an attribute
 * that cannot be read back (deleted since, or a type capture refuses) is
 * skipped, and the step commits either way. */
static void
H5VL__stream_fold_group_attrs(H5VL_stream_file_state_t *fs)
{
    size_t i, k;

    for (i = 0; i < fs->n_group_attrs; i++) {
        const char                 *path = fs->group_attrs[i];
        const char                 *at   = strrchr(path, '@');
        char                        obj[1100];
        H5VL_loc_params_t           loc;
        H5VL_attr_get_args_t        g;
        H5VL_stream_pending_entry_t e;
        hssize_t                    n;
        void                       *a, *buf = NULL;
        int                         vl_kind, taken = 0;

        for (k = 0; k < fs->n_pending; k++)
            if (fs->pending[k].kind == vs_Kind_Attr && fs->pending[k].path && !strcmp(fs->pending[k].path, path))
                break;
        if (k < fs->n_pending || !at || (size_t)(at - path) >= sizeof(obj))
            continue; /* the step wrote it itself */
        snprintf(obj, sizeof(obj), "%.*s", (int)(at - path), path);

        memset(&loc, 0, sizeof(loc));
        loc.obj_type                     = H5I_FILE;
        loc.type                         = H5VL_OBJECT_BY_NAME;
        loc.loc_data.loc_by_name.name    = obj[0] ? obj : "/";
        loc.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;
        if (NULL == (a = H5VLattr_open(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, at + 1,
                                       H5P_ATTRIBUTE_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL))) {
            H5Eclear2(H5E_DEFAULT); /* deleted since: nothing to carry */
            continue;
        }

        memset(&e, 0, sizeof(e));
        e.kind     = vs_Kind_Attr;
        e.type_id  = H5I_INVALID_HID;
        e.space_id = H5I_INVALID_HID;
        e.dcpl_id  = H5I_INVALID_HID;
        e.dapl_id  = H5I_INVALID_HID;
        g.op_type  = H5VL_ATTR_GET_TYPE;
        if (H5VLattr_get(a, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto next;
        e.type_id = g.args.get_type.type_id;
        g.op_type = H5VL_ATTR_GET_SPACE;
        if (H5VLattr_get(a, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto next;
        e.space_id = g.args.get_space.space_id;
        g.op_type  = H5VL_ATTR_GET_ACPL;
        if (H5VLattr_get(a, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto next;
        e.dcpl_id = g.args.get_acpl.acpl_id;
        if (H5VL__stream_type_unsafe_to_capture(e.type_id) != 0 || (n = H5Sget_select_npoints(e.space_id)) < 0)
            goto next;

        vl_kind = H5VL__stream_type_vl_kind(e.type_id);
        if (n > 0) {
            size_t nbytes = (size_t)n * H5Tget_size(e.type_id);

            if (NULL == (buf = malloc(nbytes)) ||
                H5VLattr_read(a, fs->file_under_vol_id, e.type_id, buf, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
                goto next;
            if (vl_kind != H5VL_STREAM_VL_NONE) {
                int rc = H5VL__stream_vl_serialize(buf, (size_t)n, e.type_id, vl_kind, &e.payload, &e.payload_len);

                H5Treclaim(e.type_id, e.space_id, H5P_DEFAULT, buf);
                if (rc < 0)
                    goto next;
            }
            else {
                e.payload     = (uint8_t *)buf; /* already in the file type, which replay writes */
                e.payload_len = nbytes;
                buf           = NULL;
            }
        }
        if (NULL == (e.path = strdup(path)) || H5VL__stream_pending_append(fs, &e) == (size_t)-1)
            goto next;
        taken = 1;

next:
        if (!taken)
            H5VL__stream_pending_entry_clear(&e);
        free(buf);
        H5VLattr_close(a, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    }
    for (i = 0; i < fs->n_group_attrs; i++)
        free(fs->group_attrs[i]);
    fs->n_group_attrs = 0;
} /* end H5VL__stream_fold_group_attrs() */

static herr_t
H5VL__stream_attr_write_impl(void *attr, hid_t mem_type_id, const void *buf, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)attr;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Write\n");
#endif

    /* M2: H5Awrite always overwrites an attribute atomically, so a
     * placeholder attribute has exactly one Attr entry -- fill in (or
     * replace) its payload in place rather than appending a new entry.
     *
     * The payload is stored in the entry's already-captured *file* type,
     * which is what replay writes it back with. A memory type that differs
     * is converted explicitly below -- it used to be memcpy'd verbatim,
     * reinterpreting one representation as another and silently storing
     * garbage. Nothing in the suite caught it because every attribute
     * scenario used matching native types; see test/t_attr_convert.c.
     */
    if (H5VL__stream_dset_capture(o)) {
        H5VL_stream_pending_entry_t *e;
        size_t                        idx;
        hssize_t                      n_elem;
        size_t                        nbytes;
        int                           vl_kind;

        /* A placeholder's own entry, or one synthesized for a live attribute
         * being written again in a later step. */
        if (H5VL__stream_step_attr_index(o, &idx) < 0)
            return -1;
        e = &o->file_state->pending[idx];

        if ((n_elem = H5Sget_select_npoints(e->space_id)) < 0)
            return -1;

        /* See H5VL__stream_type_unsafe_to_capture()'s comment: reject a
         * buffer that is not self-contained rather than memcpy-ing pointers
         * only valid in this process. Top-level VL is exempt there because
         * it is deep-serialized just below, exactly as on the dataset path. */
        if (H5VL__stream_type_unsafe_to_capture(e->type_id) != 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_capture_g,
                                 "attribute datatype cannot be captured into a step: a variable-length "
                                 "or reference type nested inside a compound or array is not "
                                 "self-contained",
                                 -1);

        vl_kind = H5VL__stream_type_vl_kind(e->type_id);
        nbytes  = (size_t)n_elem * H5Tget_size(e->type_id);

        /* This entry is mutated in place rather than appended (H5Awrite
         * overwrites atomically, so there is exactly one Attr entry per
         * attribute), so the step's byte total has to be adjusted here --
         * H5VL__stream_pending_append()'s accounting never sees this path.
         * The replacement is charged below, once its real length is known. */
        o->file_state->pending_bytes -= e->payload_len;
        free(e->payload);
        e->payload     = NULL;
        e->payload_len = 0;

        if (n_elem > 0 && vl_kind != H5VL_STREAM_VL_NONE) {
            /* Follow the pointers now, while the caller's buffer is alive --
             * see H5VL__stream_vl_serialize(). */
            if (H5VL__stream_vl_serialize(buf, (size_t)n_elem, e->type_id, vl_kind, &e->payload,
                                          &e->payload_len) < 0)
                return -1;
        }
        else if (nbytes > 0) {
            /* The payload is stored in the attribute's *file* type, which is
             * what replay writes it back with. When the caller's memory type
             * differs, the bytes in buf are not that -- copying them
             * verbatim reinterprets one type's representation as another's
             * and silently stores garbage (an int written to a double
             * attribute came back as 4.7e-313). Convert explicitly.
             *
             * H5Tconvert() works in place and needs room for the wider of
             * the two types, so the scratch buffer is sized on that, while
             * only the file type's own bytes are kept as the payload.
             * H5Tequal() short-circuits the common matching-type case, so
             * that path stays a plain memcpy exactly as before. */
            htri_t same = H5Tequal(mem_type_id, e->type_id);

            if (same < 0)
                return -1;
            if (same > 0) {
                if (NULL == (e->payload = (uint8_t *)malloc(nbytes)))
                    return -1;
                memcpy(e->payload, buf, nbytes);
                e->payload_len = nbytes;
            }
            else {
                size_t   msize = H5Tget_size(mem_type_id);
                size_t   fsize = H5Tget_size(e->type_id);
                size_t   wide  = (msize > fsize) ? msize : fsize;
                uint8_t *scratch;

                if (msize == 0 || fsize == 0)
                    return -1;
                if (NULL == (scratch = (uint8_t *)malloc((size_t)n_elem * wide)))
                    return -1;
                memcpy(scratch, buf, (size_t)n_elem * msize);
                if (H5Tconvert(mem_type_id, e->type_id, (size_t)n_elem, scratch, NULL, H5P_DEFAULT) < 0) {
                    free(scratch);
                    return -1;
                }
                if (NULL == (e->payload = (uint8_t *)malloc(nbytes))) {
                    free(scratch);
                    return -1;
                }
                memcpy(e->payload, scratch, nbytes);
                e->payload_len = nbytes;
                free(scratch);
            }
        }

        /* Charge the replacement payload to the step's byte total (the old
         * one was credited back above). */
        o->file_state->pending_bytes += e->payload_len;

        /* M4: same durability-tracking request as the dataset-write deferred
         * path above -- see H5VL__stream_make_deferred_request()'s comment. */
        if (H5VL__stream_make_deferred_request(o->file_state, req) < 0)
            return -1;

        return 0;
    }

    ret_value = H5VLattr_write(o->under_object, o->under_vol_id, mem_type_id, buf, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL__stream_attr_write_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static herr_t
H5VL_stream_attr_write(void *attr, hid_t mem_type_id, const void *buf, hid_t dxpl_id, void **req)
{
    herr_t ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_attr_write_impl(attr, mem_type_id, buf, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_attr_write() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_get
 *
 * Purpose:     Gets information about an attribute
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_attr_get(void *obj, H5VL_attr_get_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Get\n");
#endif

    /* M2: service directly from the pending entry -- see the same note in
     * H5VL_stream_dataset_get(). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER) {
        H5VL_stream_pending_entry_t *e = &o->file_state->pending[o->pending_index];

        switch (args->op_type) {
            case H5VL_ATTR_GET_SPACE:
                return (args->args.get_space.space_id = H5Scopy(e->space_id)) < 0 ? -1 : 0;
            case H5VL_ATTR_GET_TYPE:
                return (args->args.get_type.type_id = H5Tcopy(e->type_id)) < 0 ? -1 : 0;
            case H5VL_ATTR_GET_ACPL:
                return (args->args.get_acpl.acpl_id = H5Pcopy(e->dcpl_id)) < 0 ? -1 : 0;
            case H5VL_ATTR_GET_STORAGE_SIZE:
                *args->args.get_storage_size.data_size = e->payload_len;
                return 0;
            default:
                return -1;
        }
    }

    ret_value = H5VLattr_get(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_attr_get() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_specific
 *
 * Purpose:     Specific operation on attribute
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_attr_specific(void *obj, const H5VL_loc_params_t *loc_params,
                                H5VL_attr_specific_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Specific\n");
#endif

    /* M2: not supported against a placeholder -- a documented gap, not part
     * of the M2 exit-gate matrix. */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER)
        return -1;

    ret_value = H5VLattr_specific(o->under_object, loc_params, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_attr_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_optional
 *
 * Purpose:     Perform a connector-specific operation on an attribute
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_attr_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Optional\n");
#endif

    /* M2: not supported against a placeholder -- a documented gap, not part
     * of the M2 exit-gate matrix. */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER)
        return -1;

    ret_value = H5VLattr_optional(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_attr_optional() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_attr_close
 *
 * Purpose:     Closes an attribute.
 *
 * Return:      Success:    0
 *              Failure:    -1, attr not closed.
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_attr_close(void *attr, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)attr;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM ATTRIBUTE Close\n");
#endif

    /* M2: nothing underlying exists yet for a placeholder -- see the same
     * note in H5VL_stream_dataset_close(). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER) {
        /* The step may be gone already -- H5Fclose() discards an open step
         * while this handle is still open -- and with it the pending list,
         * or the slot may now belong to another entry. */
        if (o->file_state && o->file_state->pending && o->pending_index < o->file_state->n_pending &&
            o->file_state->pending[o->pending_index].owner_wrapper == o)
            o->file_state->pending[o->pending_index].owner_wrapper = NULL;
        H5VL_stream_free_obj(o);
        return 0;
    }

    ret_value = H5VLattr_close(o->under_object, o->under_vol_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    /* Release our wrapper, if underlying attribute was closed */
    if (ret_value >= 0)
        H5VL_stream_free_obj(o);

    return ret_value;
} /* end H5VL_stream_attr_close() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_create
 *
 * Purpose:     Creates a dataset in a container
 *
 * Return:      Success:    Pointer to a dataset object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_dataset_create_impl(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                 hid_t lcpl_id, hid_t type_id, hid_t space_id, hid_t dcpl_id, hid_t dapl_id,
                                 hid_t dxpl_id, void **req)
{
    H5VL_stream_t *dset;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATASET Create\n");
#endif

    /* M2: while a step is open, defer the create into the pending manifest
     * instead of touching the real file at all -- see the architecture note
     * above H5VL_stream_file_optional(). Only the common BY_SELF entry point
     * (H5Dcreate2(fid_or_gid, name, ...)) is capturable; anything else falls
     * through to the live pass-through below, uncaptured but still correct.
     */
    if (o->file_state && o->file_state->step_state == H5F_STEP_IN_STEP &&
        loc_params->type == H5VL_OBJECT_BY_SELF) {
        H5VL_stream_pending_entry_t entry;
        char                             *path = H5VL__stream_child_path(o->path, name);
        size_t                             idx;

        if (!path)
            return NULL;

        memset(&entry, 0, sizeof(entry));
        entry.kind     = vs_Kind_DsetCreate;
        entry.path     = path;
        entry.type_id  = H5Tcopy(type_id);
        entry.space_id = H5Scopy(space_id);
        entry.dcpl_id  = H5Pcopy(dcpl_id);
        entry.dapl_id  = H5Pcopy(dapl_id);
        if (entry.type_id < 0 || entry.space_id < 0 || entry.dcpl_id < 0 || entry.dapl_id < 0) {
            H5VL__stream_pending_entry_clear(&entry);
            return NULL;
        }

        if ((idx = H5VL__stream_pending_append(o->file_state, &entry)) == (size_t)-1) {
            H5VL__stream_pending_entry_clear(&entry);
            return NULL;
        }

        if (NULL == (dset = H5VL_stream_new_obj(NULL, o->under_vol_id)))
            return NULL;
        dset->file_state = o->file_state;
        H5VL__stream_file_state_incref(o->file_state);
        dset->path                                = strdup(entry.path);
        dset->obj_state                           = H5VL_STREAM_OBJ_PLACEHOLDER;
        dset->is_dataset                          = 1;
        H5VL__stream_standin_dataset(); /* for H5VL_stream_get_object(); see there */
        dset->pending_index                       = idx;
        o->file_state->pending[idx].owner_wrapper = dset;

        return (void *)dset;
    }

    under = H5VLdataset_create(o->under_object, loc_params, o->under_vol_id, name, lcpl_id, type_id, space_id,
                               dcpl_id, dapl_id, dxpl_id, req);
    if (under) {
        dset = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state,
                                           loc_params->type == H5VL_OBJECT_BY_SELF ? o->path : NULL, name);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        dset = NULL;

    return (void *)dset;
} /* end H5VL__stream_dataset_create_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static void *
H5VL_stream_dataset_create(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                 hid_t lcpl_id, hid_t type_id, hid_t space_id, hid_t dcpl_id, hid_t dapl_id,
                                 hid_t dxpl_id, void **req)
{
    void * ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_dataset_create_impl(obj, loc_params, name, lcpl_id, type_id, space_id, dcpl_id, dapl_id, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_dataset_create() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_open
 *
 * Purpose:     Opens a dataset in a container
 *
 * Return:      Success:    Pointer to a dataset object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_dataset_open_impl(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                               hid_t dapl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *dset;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATASET Open\n");
#endif

    /* M3: a reader positioned at a step resolves a bare path to whichever
     * physical step actually has it, rather than opening name literally --
     * see H5VL__stream_reader_open_dataset() and the M3 plan's "Critical
     * finding #1"/"Critical finding #3". */
    if (o->file_state && o->file_state->step_state == H5F_STEP_READING && o->path &&
        loc_params->type == H5VL_OBJECT_BY_SELF)
        return H5VL__stream_reader_open_dataset(o, name, dapl_id, dxpl_id, req);

    under = H5VLdataset_open(o->under_object, loc_params, o->under_vol_id, name, dapl_id, dxpl_id, req);
    if (under) {
        dset = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state,
                                           loc_params->type == H5VL_OBJECT_BY_SELF ? o->path : NULL, name);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        dset = NULL;

    return (void *)dset;
} /* end H5VL__stream_dataset_open_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static void *
H5VL_stream_dataset_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                               hid_t dapl_id, hid_t dxpl_id, void **req)
{
    void * ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_dataset_open_impl(obj, loc_params, name, dapl_id, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_dataset_open() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_read
 *
 * Purpose:     Reads data elements from a dataset into a buffer.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_dataset_read(size_t count, void *dset[], hid_t mem_type_id[], hid_t mem_space_id[],
                               hid_t file_space_id[], hid_t plist_id, void *buf[], void **req)
{
    void  *obj_local;        /* Local buffer for obj */
    void **obj = &obj_local; /* Array of object pointers */
    size_t i;                /* Local index variable */
    herr_t ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATASET Read\n");
#endif

    /* M2: a dataset still IN_STEP is a bookkeeping placeholder with nothing
     * underlying to read yet -- the connector state machine never lists
     * reads as legal during IN_STEP for a writer, so reject rather than
     * dereference a NULL under_object. */
    for (i = 0; i < count; i++)
        if (((H5VL_stream_t *)dset[i])->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER)
            return -1;

    /* Allocate obj array if necessary */
    if (count > 1)
        if (NULL == (obj = (void **)malloc(count * sizeof(void *))))
            return -1;

    /* Build obj array */
    for (i = 0; i < count; i++) {
        /* Get the object */
        obj[i] = ((H5VL_stream_t *)dset[i])->under_object;

        /* Make sure the class matches */
        if (((H5VL_stream_t *)dset[i])->under_vol_id != ((H5VL_stream_t *)dset[0])->under_vol_id) {
            if (obj != &obj_local)
                free(obj); /* template bug: this path returned without freeing */
            return -1;
        }
    }

    ret_value = H5VLdataset_read(count, obj, ((H5VL_stream_t *)dset[0])->under_vol_id, mem_type_id,
                                 mem_space_id, file_space_id, plist_id, buf, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, ((H5VL_stream_t *)dset[0])->under_vol_id);

    /* Free memory */
    if (obj != &obj_local)
        free(obj);

    return ret_value;
} /* end H5VL_stream_dataset_read() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_dset_capture
 *
 * Purpose:     Does a write to this dataset belong to the open step, or is
 *              it an ordinary pass-through?
 *
 *              Two cases capture. A *placeholder* is a dataset created in
 *              the step now open, not yet materialized -- M2's original and
 *              until 2026-08-15 only case. A *live* dataset written while a
 *              step is open is the second: the object exists in the file
 *              from an earlier step, and the application is writing this
 *              step's version of it through the handle it already has.
 *
 *              That second case used to fall through to the under connector,
 *              which is the most ordinary streaming pattern there is and was
 *              silently losing data both ways -- the new step captured
 *              nothing, and the write landed on the *earlier* step's copy,
 *              rewriting history that had already committed. Nothing in the
 *              suite covered it because every test either wrote a single
 *              step or created a differently-named object per step; see
 *              test/t_step_rewrite.c.
 *
 *              A write outside a step still passes straight through, which
 *              is what keeps M1's byte-identity promise for unbracketed
 *              writes.
 *
 * Return:      Non-zero to capture, 0 to pass through.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_dset_capture(H5VL_stream_t *o)
{
    if (!o)
        return 0;
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER)
        return 1;
    if (o->obj_state != H5VL_STREAM_OBJ_LIVE)
        return 0;
    /* A path is what a manifest entry is keyed on; without one (BY_IDX/
     * BY_TOKEN entry points, wrap_object) capture is skipped rather than
     * guessed at, the same rule the rest of this connector follows. */
    if (!o->file_state || !o->path || !o->under_object)
        return 0;
    if (o->file_state->is_reader)
        return 0;
    return o->file_state->step_state == H5F_STEP_IN_STEP;
} /* end H5VL__stream_dset_capture() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_step_create_index
 *
 * Purpose:     Index of the pending DsetCreate entry a write to o belongs
 *              to, creating one if this step has none.
 *
 *              A placeholder already knows its own. A live dataset being
 *              rewritten does not, so one is synthesized from the object
 *              itself -- its real datatype, extent and DCPL, read back
 *              through the under connector rather than inferred from the
 *              write, so the step's copy is created exactly as the original
 *              was (same chunking, same filters) and carries the whole
 *              extent even when the write covers part of it.
 *
 *              Synthesizing a create rather than teaching replay to reuse an
 *              earlier step's object is deliberate: it is precisely what the
 *              application would have produced by re-creating the dataset
 *              each step, which is the pattern that already worked and the
 *              one dev-plan.md decision #2 describes -- successive versions
 *              of one named object, landing group-based at /step/<n>/.
 *
 * Return:      0 on success (*out_index set), -1 on failure.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_step_create_index(H5VL_stream_t *o, size_t *out_index)
{
    H5VL_stream_file_state_t   *fs = o->file_state;
    H5VL_stream_pending_entry_t ce;
    H5VL_dataset_get_args_t     gargs;
    size_t                      k, idx;

    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER) {
        *out_index = o->pending_index;
        return 0;
    }

    /* One synthesized create per path per step: a second write to the same
     * live dataset in the same step joins the first one's entry, exactly as
     * two writes to a placeholder do. */
    for (k = 0; k < fs->n_pending; k++)
        if (fs->pending[k].kind == vs_Kind_DsetCreate && fs->pending[k].path &&
            strcmp(fs->pending[k].path, o->path) == 0) {
            *out_index = k;
            return 0;
        }

    memset(&ce, 0, sizeof(ce));
    ce.kind    = vs_Kind_DsetCreate;
    ce.type_id = H5I_INVALID_HID;
    ce.space_id = H5I_INVALID_HID;
    ce.dcpl_id = H5I_INVALID_HID;
    ce.dapl_id = H5I_INVALID_HID;

    memset(&gargs, 0, sizeof(gargs));
    gargs.op_type = H5VL_DATASET_GET_TYPE;
    if (H5VLdataset_get(o->under_object, o->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
        return -1;
    ce.type_id = gargs.args.get_type.type_id;

    /* A deferred H5Dset_extent() (H5VL_stream_dataset_specific()) means the
     * real object's own extent is stale -- under_object was never actually
     * resized, to avoid mutating an earlier step's committed storage.
     * Synthesizing this step's create from the override, not the real
     * object, is what makes the resize actually land: this step's own
     * replayed copy is created at the NEW size, exactly as if the
     * application had re-created the dataset at that size itself. */
    if (o->pending_resize_space > 0)
        ce.space_id = H5Scopy(o->pending_resize_space);
    else {
        memset(&gargs, 0, sizeof(gargs));
        gargs.op_type = H5VL_DATASET_GET_SPACE;
        if (H5VLdataset_get(o->under_object, o->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0) {
            H5VL__stream_pending_entry_clear(&ce);
            return -1;
        }
        ce.space_id = gargs.args.get_space.space_id;
    }
    if (ce.space_id < 0) {
        H5VL__stream_pending_entry_clear(&ce);
        return -1;
    }

    memset(&gargs, 0, sizeof(gargs));
    gargs.op_type = H5VL_DATASET_GET_DCPL;
    if (H5VLdataset_get(o->under_object, o->under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0) {
        H5VL__stream_pending_entry_clear(&ce);
        return -1;
    }
    ce.dcpl_id = gargs.args.get_dcpl.dcpl_id;

    if (NULL == (ce.path = strdup(o->path))) {
        H5VL__stream_pending_entry_clear(&ce);
        return -1;
    }

    /* owner_wrapper stays NULL: o already owns a live under object, from the
     * step that created it, and must keep pointing at it -- replay closes
     * the copy it makes for this step instead of rewiring the handle. */
    if ((idx = H5VL__stream_pending_append(fs, &ce)) == (size_t)-1) {
        H5VL__stream_pending_entry_clear(&ce);
        return -1;
    }

    *out_index = idx;
    return 0;
} /* end H5VL__stream_step_create_index() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_write
 *
 * Purpose:     Writes data elements from a buffer into a dataset.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_dataset_write_impl(size_t count, void *dset[], hid_t mem_type_id[], hid_t mem_space_id[],
                                hid_t file_space_id[], hid_t plist_id, const void *buf[], void **req)
{
    void  *obj_local;        /* Local buffer for obj */
    void **obj = &obj_local; /* Array of object pointers */
    size_t i;                /* Local index variable */
    size_t n_capture = 0;
    herr_t ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATASET Write\n");
#endif

    for (i = 0; i < count; i++)
        if (H5VL__stream_dset_capture((H5VL_stream_t *)dset[i]))
            n_capture++;

    /* M2: an H5Dwrite_multi() batch mixing captured and pass-through
     * datasets is not supported -- a combination the exit-gate matrix does
     * not exercise. Either every dataset in the batch is captured, or none
     * are. */
    if (n_capture > 0 && n_capture < count)
        return -1;

    if (n_capture == count) {
        /* Every write in this call targets a dataset deferred into the
         * current step: capture each as its own DsetWrite entry (one entry
         * per H5Dwrite call, carrying its own selection -- what makes
         * multiple partial-hyperslab writes to the same dataset in one step
         * work independently) instead of touching the real file.
         *
         * The captured buffer is a flat copy of exactly npoints(file
         * selection) elements, read starting at buf[i] -- correct for a
         * *simple* mem_space_id sized to match the file selection's npoints
         * (the standard partial-write idiom, and what this connector's own
         * tests use), or for H5S_ALL/H5S_ALL on a whole-dataset write.
         *
         * It is NOT correct for mem_space_id == H5S_ALL paired with a
         * *partial* file_space_id: per H5VLnative_dataset.c, H5S_ALL for the
         * memory space reuses the file space's selection object outright,
         * so the effective memory selection is the same hyperslab applied
         * to buf[i] as if it pointed at a same-extent buffer -- not "the
         * first npoints elements". Capturing that correctly would need to
         * honor the selection's offset/stride when copying out of buf[i],
         * which M2 does not implement; it assumes the simple-mem-space
         * idiom above instead.
         */
        for (i = 0; i < count; i++) {
            H5VL_stream_t                *o = (H5VL_stream_t *)dset[i];
            size_t                        create_index;
            hid_t                         resolved_fspace;
            hid_t                         resolved_mspace;
            hssize_t                      n_elem;
            H5VL_stream_pending_entry_t   write_entry;
            int                           vl_kind;

            /* Which pending DsetCreate this write belongs to. For a
             * placeholder that is the one its own H5Dcreate() left behind;
             * for a live dataset being rewritten in a later step, the step
             * gets a synthesized one (see H5VL__stream_step_create_index()).
             * Resolved to an index rather than a pointer because appending
             * may reallocate the pending array. */
            if (H5VL__stream_step_create_index(o, &create_index) < 0)
                return -1;
            resolved_fspace = H5VL__stream_resolve_space(file_space_id[i],
                                                          o->file_state->pending[create_index].space_id);
            /* The capture below packs a contiguous run out of buf[i], which is
             * what the caller asked for only when the MEMORY selection is the
             * leading n_elem elements. This argument used to be ignored
             * entirely -- see H5VL__stream_gather_mem() for the silent
             * corruption that produced and how it was found. H5S_ALL resolves
             * to the file selection, matching what the under connector would
             * do with the same pair. */
            resolved_mspace = H5VL__stream_resolve_space(mem_space_id[i], resolved_fspace);

            if ((n_elem = H5Sget_select_npoints(resolved_fspace)) < 0)
                return -1;

            memset(&write_entry, 0, sizeof(write_entry));
            write_entry.kind     = vs_Kind_DsetWrite;
            write_entry.path     = strdup(o->path);
            write_entry.type_id  = H5Tcopy(mem_type_id[i]);
            write_entry.space_id = H5Scopy(resolved_fspace);
            write_entry.dcpl_id  = H5I_INVALID_HID;
            write_entry.dapl_id  = H5I_INVALID_HID;
            if (!write_entry.path || write_entry.type_id < 0 || write_entry.space_id < 0) {
                H5VL__stream_pending_entry_clear(&write_entry);
                return -1;
            }

            /* See H5VL__stream_type_unsafe_to_capture()'s comment: a raw
             * memcpy of a buffer that is not self-contained captures
             * pointers only valid in this process, not portable bytes --
             * reject rather than silently corrupt on replay. Top-level VL
             * shapes are exempt because they are deep-serialized just below
             * instead of memcpy'd. */
            if (H5VL__stream_type_unsafe_to_capture(write_entry.type_id) != 0) {
                H5VL__stream_pending_entry_clear(&write_entry);
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_capture_g,
                                     "datatype cannot be captured into a step: a variable-length or "
                                     "reference type nested inside a compound or array is not "
                                     "self-contained, and replaying it later would read through pointers "
                                     "valid only in the writing process",
                                     -1);
            }

            vl_kind = H5VL__stream_type_vl_kind(write_entry.type_id);

            if (n_elem > 0 && vl_kind != H5VL_STREAM_VL_NONE) {
                /* Not self-contained bytes -- follow the pointers now, while
                 * the application's buffer is still alive.
                 *
                 * H5VL__stream_vl_serialize() walks the leading n_elem
                 * elements, so it is only correct for a packed memory
                 * selection. Gathering a VL buffer would mean following
                 * pointers in selection order, which that function does not
                 * do; refuse rather than serialize the wrong elements. Same
                 * reasoning as H5VL__stream_gather_mem()'s own refuse path. */
                if (!H5VL__stream_mem_sel_is_packed(resolved_mspace, (size_t)n_elem)) {
                    H5VL__stream_pending_entry_clear(&write_entry);
                    H5VL_STREAM_GOTO_ERR(H5VL_stream_err_capture_g,
                                         "a variable-length write captured into a step needs a packed "
                                         "memory selection: gathering one would mean following pointers "
                                         "in selection order, which this connector does not do",
                                         -1);
                }
                if (H5VL__stream_vl_serialize(buf[i], (size_t)n_elem, write_entry.type_id, vl_kind,
                                              &write_entry.payload, &write_entry.payload_len) < 0) {
                    H5VL__stream_pending_entry_clear(&write_entry);
                    return -1;
                }
            }
            else if (n_elem > 0) {
                size_t elem_size = H5Tget_size(write_entry.type_id);
                size_t nbytes    = (size_t)n_elem * elem_size;

                if (NULL == (write_entry.payload = (uint8_t *)malloc(nbytes))) {
                    H5VL__stream_pending_entry_clear(&write_entry);
                    return -1;
                }
                if (H5VL__stream_gather_mem(buf[i], resolved_mspace, elem_size, (size_t)n_elem,
                                            write_entry.payload) < 0) {
                    H5VL__stream_pending_entry_clear(&write_entry);
                    H5VL_STREAM_GOTO_ERR(H5VL_stream_err_capture_g,
                                         "memory selection cannot be gathered into a step: point and "
                                         "irregular selections, and selections needing more contiguous "
                                         "runs than the connector's cap, are refused rather than "
                                         "captured incorrectly",
                                         -1);
                }
                write_entry.payload_len = nbytes;
            }

            if (H5VL__stream_pending_append(o->file_state, &write_entry) == (size_t)-1) {
                H5VL__stream_pending_entry_clear(&write_entry);
                return -1;
            }
        }

        /* M4: the buffer is already safely copied above; what a caller that
         * passed a non-NULL req is waiting on is durability -- end_step()'s
         * replay landing this batch in the underlying file. One request
         * covers the whole batch, matching count == 1 request per H5VL
         * dataset-write call regardless of how many datasets it targets. */
        if (H5VL__stream_make_deferred_request(((H5VL_stream_t *)dset[0])->file_state, req) < 0)
            return -1;

        return 0;
    }

    /* Allocate obj array if necessary */
    if (count > 1)
        if (NULL == (obj = (void **)malloc(count * sizeof(void *))))
            return -1;

    /* Build obj array */
    for (i = 0; i < count; i++) {
        /* Get the object */
        obj[i] = ((H5VL_stream_t *)dset[i])->under_object;

        /* Make sure the class matches */
        if (((H5VL_stream_t *)dset[i])->under_vol_id != ((H5VL_stream_t *)dset[0])->under_vol_id) {
            if (obj != &obj_local)
                free(obj); /* template bug: this path returned without freeing */
            return -1;
        }
    }

    ret_value = H5VLdataset_write(count, obj, ((H5VL_stream_t *)dset[0])->under_vol_id, mem_type_id,
                                  mem_space_id, file_space_id, plist_id, buf, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, ((H5VL_stream_t *)dset[0])->under_vol_id);

    /* Free memory */
    if (obj != &obj_local)
        free(obj);

    return ret_value;
} /* end H5VL__stream_dataset_write_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static herr_t
H5VL_stream_dataset_write(size_t count, void *dset[], hid_t mem_type_id[], hid_t mem_space_id[],
                                hid_t file_space_id[], hid_t plist_id, const void *buf[], void **req)
{
    herr_t ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_dataset_write_impl(count, dset, mem_type_id, mem_space_id, file_space_id, plist_id, buf, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_dataset_write() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_get
 *
 * Purpose:     Gets information about a dataset
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_dataset_get(void *dset, H5VL_dataset_get_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)dset;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATASET Get\n");
#endif

    /* M2: a placeholder has no underlying object to ask -- service directly
     * from the pending entry's still-live type/space/dcpl/dapl copies
     * instead, since apps commonly call e.g. H5Dget_space() right after
     * H5Dcreate2() and before end_step(). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER) {
        H5VL_stream_pending_entry_t *e = &o->file_state->pending[o->pending_index];

        switch (args->op_type) {
            case H5VL_DATASET_GET_SPACE:
                return (args->args.get_space.space_id = H5Scopy(e->space_id)) < 0 ? -1 : 0;
            case H5VL_DATASET_GET_TYPE:
                return (args->args.get_type.type_id = H5Tcopy(e->type_id)) < 0 ? -1 : 0;
            case H5VL_DATASET_GET_DCPL:
                return (args->args.get_dcpl.dcpl_id = H5Pcopy(e->dcpl_id)) < 0 ? -1 : 0;
            case H5VL_DATASET_GET_DAPL:
                return (args->args.get_dapl.dapl_id = H5Pcopy(e->dapl_id)) < 0 ? -1 : 0;
            case H5VL_DATASET_GET_STORAGE_SIZE:
                *args->args.get_storage_size.storage_size = 0;
                return 0;
            case H5VL_DATASET_GET_SPACE_STATUS:
                *args->args.get_space_status.status = H5D_SPACE_STATUS_NOT_ALLOCATED;
                return 0;
            default:
                return -1;
        }
    }

    /* A deferred H5Dset_extent() (see H5VL_stream_dataset_specific()) --
     * under_object itself was never actually resized, so answering from
     * it here would show the caller's own H5Dset_extent() as having had
     * no effect. Only GET_SPACE is overridden: GET_STORAGE_SIZE and
     * GET_SPACE_STATUS still answer from the real (unresized) object,
     * a known, narrower gap than the one this override closes. */
    if (o->pending_resize_space > 0 && args->op_type == H5VL_DATASET_GET_SPACE)
        return (args->args.get_space.space_id = H5Scopy(o->pending_resize_space)) < 0 ? -1 : 0;

    ret_value = H5VLdataset_get(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_dataset_get() */

/*-------------------------------------------------------------------------
 * The /stream overlay: a timeline view of each dataset, for tools that read
 * the file natively (h5py, h5dump, H5Web through h5grove or h5wasm), which
 * otherwise see only the /step/<n>/ layout.
 *
 * /stream<path>/data is a virtual dataset shaped [rows, dims...]. Row j is
 * the dataset's state as of step first_step + j (an attribute on it). It reads
 * /stream/.steps<path>/j, a hard link to the step's own copy -- or, for a
 * step that did not write the dataset, to the last copy that did. So a row
 * is "the state as of that step", no data is copied, and there is never a
 * gap. The mapping is one "printf" source name, /stream/.steps<path>/%b,
 * with an unlimited first dimension, so the view grows by itself as links
 * are added: one hard link per covered dataset per step.
 *
 * A dataset growing along its first dimension -- the [nP, i, j] frame stack
 * of a NeXus detector -- is covered differently, because its row is a frame,
 * not a step, and each step's copy holds only the frames that step wrote
 * (carry-forward is 1-D only). /stream<path>/data is then [frames, i, j], and row
 * k reads /stream/.frames<path>/k: a one-mapping virtual dataset, made when
 * the frame first appears, that selects row k of the copy of the step that
 * wrote it. Still no data is copied -- one small object per frame. A frame
 * rewritten by a later step keeps showing its first version.
 *
 * The layout is NeXus, so silx and H5Web plot it: /stream is an NXentry
 * whose @default names the first dataset covered, and each /stream<path> an
 * NXdata with the view as "data" (@interpretation spectrum or image) and a
 * "step" axis, the step each row came from.
 *
 * Covered: datasets whose shape cannot change (current dims == max dims),
 * or that grow along the first dimension only (rank 2 or more), and whose
 * type is not variable-length. Not with a retention policy (the links
 * would keep pruned steps alive), and not for a parallel writer (every rank
 * would have to create the same objects collectively). Opt-in:
 * H5VL_stream_config_t.overlay or VOL_STREAM_OVERLAY.
 *-------------------------------------------------------------------------
 */
static int
H5VL__stream_overlay_enabled(const H5VL_stream_file_state_t *fs)
{
    const char *s = getenv("VOL_STREAM_OVERLAY");

    if (s)
        return !(s[0] == '\0' || s[0] == '0' || s[0] == 'n' || s[0] == 'N' || s[0] == 'f' || s[0] == 'F');
    return fs->cfg_overlay;
} /* end H5VL__stream_overlay_enabled() */

/* path with '%' doubled: H5Pset_virtual()'s source names escape it. */
static size_t
H5VL__stream_vds_escape(char *out, size_t out_len, const char *path)
{
    size_t o = 0;

    for (; *path && o + 3 < out_len; path++) {
        if (*path == '%')
            out[o++] = '%';
        out[o++] = *path;
    }
    out[o] = '\0';
    return o;
} /* end H5VL__stream_vds_escape() */

/* The printf source name /stream<dir><path>/%b, dir ".steps" or ".frames". */
static void
H5VL__stream_overlay_src_name(char *out, size_t out_len, const char *dir, const char *path)
{
    size_t o = (size_t)snprintf(out, out_len, "/stream%s", dir);

    o += H5VL__stream_vds_escape(out + o, out_len - o, path);
    snprintf(out + o, out_len - o, "/%%b");
} /* end H5VL__stream_overlay_src_name() */

/* Does obj (a kind object in the under file) carry attribute aname? */
static int
H5VL__stream_overlay_attr_exists(H5VL_stream_file_state_t *fs, void *obj, H5I_type_t kind, const char *aname)
{
    H5VL_attr_specific_args_t args;
    H5VL_loc_params_t         self;
    hbool_t                   exists = 0;

    memset(&self, 0, sizeof(self));
    self.obj_type                = kind;
    self.type                    = H5VL_OBJECT_BY_SELF;
    args.op_type                 = H5VL_ATTR_EXISTS;
    args.args.exists.name        = aname;
    args.args.exists.exists      = &exists;
    if (H5VLattr_specific(obj, &self, fs->file_under_vol_id, &args, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
        return -1;
    return exists ? 1 : 0;
} /* end H5VL__stream_overlay_attr_exists() */

/* Attribute aname on obj: n UTF-8 strings (a scalar string if n is 0), or
 * with vals NULL the scalar int *ival. */
static int
H5VL__stream_overlay_attr(H5VL_stream_file_state_t *fs, void *obj, H5I_type_t kind, const char *aname,
                          const char *const *vals, size_t n, const int *ival)
{
    H5VL_loc_params_t self;
    hsize_t           dn = n;
    hid_t             type, space;
    void             *a;
    int               ret = -1;

    memset(&self, 0, sizeof(self));
    self.obj_type = kind;
    self.type     = H5VL_OBJECT_BY_SELF;
    if (vals) {
        if ((type = H5Tcopy(H5T_C_S1)) < 0)
            return -1;
        if (H5Tset_size(type, H5T_VARIABLE) < 0 || H5Tset_cset(type, H5T_CSET_UTF8) < 0) {
            H5Tclose(type);
            return -1;
        }
    }
    else if ((type = H5Tcopy(H5T_NATIVE_INT)) < 0)
        return -1;
    if ((space = n ? H5Screate_simple(1, &dn, NULL) : H5Screate(H5S_SCALAR)) < 0) {
        H5Tclose(type);
        return -1;
    }
    if ((a = H5VLattr_create(obj, &self, fs->file_under_vol_id, aname, type, space, H5P_ATTRIBUTE_CREATE_DEFAULT,
                             H5P_ATTRIBUTE_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL))) {
        ret = H5VLattr_write(a, fs->file_under_vol_id, type, vals ? (const void *)vals : (const void *)ival,
                             H5P_DATASET_XFER_DEFAULT, NULL) < 0
                  ? -1
                  : 0;
        H5VLattr_close(a, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    }
    H5Sclose(space);
    H5Tclose(type);
    return ret;
} /* end H5VL__stream_overlay_attr() */

/* The NXdata's axis: rows [row, row + nrows) of /stream<path>/step are step n. */
static int
H5VL__stream_overlay_axis(H5VL_stream_file_state_t *fs, const char *path, uint64_t row, uint64_t nrows,
                          uint64_t n)
{
    H5VL_dataset_specific_args_t sargs;
    H5VL_dataset_get_args_t      gargs;
    H5VL_loc_params_t            loc;
    char                         name[1100];
    hsize_t                      ext = row + nrows, start = row, count = nrows;
    hid_t                        fspace = H5I_INVALID_HID, mspace = H5I_INVALID_HID;
    hid_t                        mtype = H5T_NATIVE_UINT64;
    uint64_t                    *vals;
    uint64_t                     i;
    void                        *ds;
    int                          ret = -1;

    if (nrows == 0)
        return 0;
    if (NULL == (vals = (uint64_t *)malloc(nrows * sizeof(*vals))))
        return -1;
    for (i = 0; i < nrows; i++)
        vals[i] = n;
    memset(&loc, 0, sizeof(loc));
    loc.obj_type = H5I_FILE;
    loc.type     = H5VL_OBJECT_BY_SELF;
    snprintf(name, sizeof(name), "/stream%s/step", path);
    if (NULL == (ds = H5VLdataset_open(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, name,
                                        H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL))) {
        free(vals);
        return -1;
    }
    memset(&sargs, 0, sizeof(sargs));
    sargs.op_type               = H5VL_DATASET_SET_EXTENT;
    sargs.args.set_extent.size  = &ext;
    gargs.op_type               = H5VL_DATASET_GET_SPACE;
    if (H5VLdataset_specific(ds, fs->file_under_vol_id, &sargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0 ||
        H5VLdataset_get(ds, fs->file_under_vol_id, &gargs, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
        goto done;
    fspace = gargs.args.get_space.space_id;
    if (H5Sselect_hyperslab(fspace, H5S_SELECT_SET, &start, NULL, &count, NULL) < 0 ||
        (mspace = H5Screate_simple(1, &count, NULL)) < 0 ||
        H5VLdataset_write(1, &ds, fs->file_under_vol_id, &mtype, &mspace, &fspace, H5P_DATASET_XFER_DEFAULT,
                          (const void **)&vals, NULL) < 0)
        goto done;
    ret = 0;
done:
    if (mspace >= 0)
        H5Sclose(mspace);
    if (fspace >= 0)
        H5Sclose(fspace);
    H5VLdataset_close(ds, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    free(vals);
    return ret;
} /* end H5VL__stream_overlay_axis() */

/* Start covering path, first written in step k. Returns the new entry,
 * dead if the dataset is not eligible or the objects could not be made. */
static H5VL_stream_overlay_t *
H5VL__stream_overlay_start(H5VL_stream_file_state_t *fs, const char *path, uint64_t k)
{
    H5VL_stream_overlay_t *e, *grown;
    H5VL_loc_params_t      loc;
    char                   name[1100], src[1200];
    void                  *ds = NULL, *vds = NULL, *grp = NULL, *attr = NULL;
    hid_t                  type = H5I_INVALID_HID, space = H5I_INVALID_HID, vspace = H5I_INVALID_HID;
    hid_t                  dcpl = H5I_INVALID_HID, lcpl = H5I_INVALID_HID, ascalar = H5I_INVALID_HID;
    hsize_t                dims[H5S_MAX_RANK], maxdims[H5S_MAX_RANK];
    hsize_t                vdims[H5S_MAX_RANK + 1], vmax[H5S_MAX_RANK + 1];
    hsize_t                vstart[H5S_MAX_RANK + 1], vcount[H5S_MAX_RANK + 1], vblock[H5S_MAX_RANK + 1];
    int                    rank, d, ok = 0;

    if (fs->n_overlay == fs->cap_overlay) {
        size_t new_cap = fs->cap_overlay ? fs->cap_overlay * 2 : 8;

        if (NULL == (grown = (H5VL_stream_overlay_t *)realloc(fs->overlay, new_cap * sizeof(*grown))))
            return NULL;
        fs->overlay     = grown;
        fs->cap_overlay = new_cap;
    }
    e             = &fs->overlay[fs->n_overlay];
    e->path       = strdup(path);
    e->first_step = k;
    e->dead       = 1;
    e->growing    = 0;
    e->frames     = 0;
    if (!e->path)
        return NULL;
    fs->n_overlay++;

    memset(&loc, 0, sizeof(loc));
    loc.obj_type = H5I_FILE;
    loc.type     = H5VL_OBJECT_BY_SELF;

    /* The step's own copy says what the dataset is. */
    snprintf(name, sizeof(name), "/step/%llu%s", (unsigned long long)k, path);
    if (NULL == (ds = H5VLdataset_open(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, name,
                                        H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL)))
        return e;
    {
        H5VL_dataset_get_args_t g;

        g.op_type = H5VL_DATASET_GET_TYPE;
        if (H5VLdataset_get(ds, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        type      = g.args.get_type.type_id;
        g.op_type = H5VL_DATASET_GET_SPACE;
        if (H5VLdataset_get(ds, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        space = g.args.get_space.space_id;
    }
    if (H5VL__stream_type_vl_kind(type) != H5VL_STREAM_VL_NONE ||
        (rank = H5Sget_simple_extent_dims(space, dims, maxdims)) < 0 || rank >= H5S_MAX_RANK)
        goto done;
    for (d = 1; d < rank; d++)
        if (maxdims[d] != dims[d])
            goto done; /* a trailing dimension can change: rows would not line up */
    if (maxdims[0] != dims[0]) {
        if (rank < 2)
            goto done; /* a growing 1-D series: one object per element is too many */
        e->growing = 1;
    }

    if (e->growing) {
        /* [frames, dims[1..]...]: row k is /stream/.frames<path>/k, itself
         * a virtual dataset of shape dims[1..] (H5VL__stream_overlay_frames()). */
        vdims[0]  = 0;
        vmax[0]   = H5S_UNLIMITED;
        vstart[0] = 0;
        vcount[0] = H5S_UNLIMITED;
        vblock[0] = 1;
        for (d = 1; d < rank; d++) {
            vdims[d] = vmax[d] = vblock[d] = dims[d];
            vstart[d]                      = 0;
            vcount[d]                      = 1;
        }
        H5Sclose(space);
        space = H5I_INVALID_HID;
        H5VL__stream_overlay_src_name(src, sizeof(src), "/.frames", path);
        if ((space = H5Screate_simple(rank - 1, dims + 1, NULL)) < 0 ||
            (vspace = H5Screate_simple(rank, vdims, vmax)) < 0)
            goto done;
        rank--; /* the view's rank is rank + 1 below, as for a fixed-shape dataset */
    }
    else {
        /* The virtual dataset: [rows, dims...], rows unlimited. */
        vdims[0]  = 0;
        vmax[0]   = H5S_UNLIMITED;
        vstart[0] = 0;
        vcount[0] = H5S_UNLIMITED;
        vblock[0] = 1;
        for (d = 0; d < rank; d++) {
            vdims[d + 1] = vmax[d + 1] = vblock[d + 1] = dims[d];
            vstart[d + 1]                              = 0;
            vcount[d + 1]                              = 1;
        }
        H5VL__stream_overlay_src_name(src, sizeof(src), "/.steps", path);
        if ((vspace = H5Screate_simple(rank + 1, vdims, vmax)) < 0)
            goto done;
    }
    if (H5Sselect_hyperslab(vspace, H5S_SELECT_SET, vstart, NULL, vcount, vblock) < 0 ||
        (dcpl = H5Pcreate(H5P_DATASET_CREATE)) < 0 || H5Pset_virtual(dcpl, vspace, ".", src, space) < 0 ||
        (lcpl = H5Pcreate(H5P_LINK_CREATE)) < 0 || H5Pset_create_intermediate_group(lcpl, 1) < 0)
        goto done;

    /* Where its rows' links (or frames) live. Made with the replay's own
     * helper: H5VLgroup_create() does not honor an LCPL's intermediate-group
     * setting, which only an API call applies. */
    snprintf(name, sizeof(name), "/stream/%s%s", e->growing ? ".frames" : ".steps", path);
    if (NULL == (grp = H5VL__stream_replay_ensure_group(H5VL__stream_file_under(fs), fs->file_under_vol_id,
                                                          name)))
        goto done;
    H5VLgroup_close(grp, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    grp = NULL;

    /* /stream is an NXentry whose default plot is the first dataset covered. */
    if (NULL == (grp = H5VL__stream_replay_ensure_group(H5VL__stream_file_under(fs), fs->file_under_vol_id,
                                                          "/stream")))
        goto done;
    {
        int has = H5VL__stream_overlay_attr_exists(fs, grp, H5I_GROUP, "NX_class");
        const char *nxentry = "NXentry", *def = path + 1;

        if (has < 0 || (!has && (H5VL__stream_overlay_attr(fs, grp, H5I_GROUP, "NX_class", &nxentry, 0, NULL) < 0 ||
                                 H5VL__stream_overlay_attr(fs, grp, H5I_GROUP, "default", &def, 0, NULL) < 0)))
            goto done;
    }
    H5VLgroup_close(grp, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    grp = NULL;

    /* /stream<path> is an NXdata: the view as "data", plotted against the
     * step each row came from, "step". */
    snprintf(name, sizeof(name), "/stream%s", path);
    if (NULL == (grp = H5VL__stream_replay_ensure_group(H5VL__stream_file_under(fs), fs->file_under_vol_id,
                                                          name)))
        goto done;
    {
        const char *axes[H5S_MAX_RANK + 1], *nxdata = "NXdata", *signal = "data";
        int         zero = 0;

        axes[0] = "step";
        for (d = 1; d <= rank; d++)
            axes[d] = ".";
        if (H5VL__stream_overlay_attr(fs, grp, H5I_GROUP, "NX_class", &nxdata, 0, NULL) < 0 ||
            H5VL__stream_overlay_attr(fs, grp, H5I_GROUP, "signal", &signal, 0, NULL) < 0 ||
            H5VL__stream_overlay_attr(fs, grp, H5I_GROUP, "axes", axes, (size_t)rank + 1, NULL) < 0 ||
            H5VL__stream_overlay_attr(fs, grp, H5I_GROUP, "step_indices", NULL, 0, &zero) < 0)
            goto done;
    }
    {
        hsize_t zero = 0, unlim = H5S_UNLIMITED, chunk = 64;
        hid_t   aspace = H5I_INVALID_HID, adcpl = H5I_INVALID_HID;
        void   *axis   = NULL;

        snprintf(name, sizeof(name), "/stream%s/step", path);
        if ((aspace = H5Screate_simple(1, &zero, &unlim)) >= 0 && (adcpl = H5Pcreate(H5P_DATASET_CREATE)) >= 0 &&
            H5Pset_chunk(adcpl, 1, &chunk) >= 0)
            axis = H5VLdataset_create(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, name,
                                      H5P_LINK_CREATE_DEFAULT, H5T_STD_U64LE, aspace, adcpl,
                                      H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
        if (aspace >= 0)
            H5Sclose(aspace);
        if (adcpl >= 0)
            H5Pclose(adcpl);
        if (!axis)
            goto done;
        H5VLdataset_close(axis, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    }

    snprintf(name, sizeof(name), "/stream%s/data", path);
    if (H5Sset_extent_simple(vspace, rank + 1, vdims, vmax) < 0 ||
        NULL == (vds = H5VLdataset_create(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, name, lcpl,
                                           type, vspace, dcpl, H5P_DATASET_ACCESS_DEFAULT,
                                           H5P_DATASET_XFER_DEFAULT, NULL)))
        goto done;
    if (rank == 1 || rank == 2) {
        /* One axis for rank + 1 dimensions: say how to draw the rest. */
        const char *interp = rank == 1 ? "spectrum" : "image";

        if (H5VL__stream_overlay_attr(fs, vds, H5I_DATASET, "interpretation", &interp, 0, NULL) < 0)
            goto done;
    }

    /* Row j is step first_step + j. (A growing dataset's row is a frame.) */
    if (!e->growing) {
        H5VL_loc_params_t self;
        uint64_t          first = k;

        memset(&self, 0, sizeof(self));
        self.obj_type = H5I_DATASET;
        self.type     = H5VL_OBJECT_BY_SELF;
        if ((ascalar = H5Screate(H5S_SCALAR)) < 0 ||
            NULL == (attr = H5VLattr_create(vds, &self, fs->file_under_vol_id, "first_step",
                                             H5T_NATIVE_UINT64, ascalar, H5P_ATTRIBUTE_CREATE_DEFAULT,
                                             H5P_ATTRIBUTE_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL)) ||
            H5VLattr_write(attr, fs->file_under_vol_id, H5T_NATIVE_UINT64, &first, H5P_DATASET_XFER_DEFAULT,
                           NULL) < 0)
            goto done;
    }
    ok = 1;

done:
    if (attr)
        H5VLattr_close(attr, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    if (vds)
        H5VLdataset_close(vds, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    if (grp)
        H5VLgroup_close(grp, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    H5VLdataset_close(ds, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    if (ascalar >= 0)
        H5Sclose(ascalar);
    if (lcpl >= 0)
        H5Pclose(lcpl);
    if (dcpl >= 0)
        H5Pclose(dcpl);
    if (vspace >= 0)
        H5Sclose(vspace);
    if (space >= 0)
        H5Sclose(space);
    if (type >= 0)
        H5Tclose(type);
    e->dead = !ok;
    return e;
} /* end H5VL__stream_overlay_start() */

/* A growing dataset's new frames, from step n's copy: one virtual dataset
 * per frame at /stream/.frames<path>/<k>, selecting row k of /step/n<path>.
 * Returns -1 if a frame could not be mapped (the view would end there). */
static int
H5VL__stream_overlay_frames(H5VL_stream_file_state_t *fs, H5VL_stream_overlay_t *e, uint64_t n)
{
    H5VL_loc_params_t loc;
    char              name[1100], src[1200];
    void             *ds, *fds;
    hid_t             type = H5I_INVALID_HID, space = H5I_INVALID_HID, fspace = H5I_INVALID_HID;
    hid_t             dcpl = H5I_INVALID_HID;
    hsize_t           dims[H5S_MAX_RANK], start[H5S_MAX_RANK], count[H5S_MAX_RANK];
    uint64_t          j;
    int               rank, d, ret = -1;

    memset(&loc, 0, sizeof(loc));
    loc.obj_type = H5I_FILE;
    loc.type     = H5VL_OBJECT_BY_SELF;
    snprintf(name, sizeof(name), "/step/%llu%s", (unsigned long long)n, e->path);
    if (NULL == (ds = H5VLdataset_open(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, name,
                                        H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL)))
        return -1;
    {
        H5VL_dataset_get_args_t g;

        g.op_type = H5VL_DATASET_GET_TYPE;
        if (H5VLdataset_get(ds, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        type      = g.args.get_type.type_id;
        g.op_type = H5VL_DATASET_GET_SPACE;
        if (H5VLdataset_get(ds, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        space = g.args.get_space.space_id;
    }
    if ((rank = H5Sget_simple_extent_dims(space, dims, NULL)) < 2 ||
        (fspace = H5Screate_simple(rank - 1, dims + 1, NULL)) < 0)
        goto done;
    {
        size_t o = (size_t)snprintf(src, sizeof(src), "/step/%llu", (unsigned long long)n);

        H5VL__stream_vds_escape(src + o, sizeof(src) - o, e->path);
    }
    for (d = 0; d < rank; d++) {
        start[d] = 0;
        count[d] = dims[d];
    }
    count[0] = 1;
    for (j = e->frames; j < dims[0]; j++) {
        start[0] = j;
        if ((dcpl = H5Pcreate(H5P_DATASET_CREATE)) < 0 ||
            H5Sselect_hyperslab(space, H5S_SELECT_SET, start, NULL, count, NULL) < 0 ||
            H5Pset_virtual(dcpl, fspace, ".", src, space) < 0)
            goto done;
        snprintf(name, sizeof(name), "/stream/.frames%s/%llu", e->path, (unsigned long long)j);
        if (NULL == (fds = H5VLdataset_create(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, name,
                                               H5P_LINK_CREATE_DEFAULT, type, fspace, dcpl,
                                               H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL)))
            goto done;
        H5VLdataset_close(fds, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
        H5Pclose(dcpl);
        dcpl = H5I_INVALID_HID;
        e->frames = j + 1;
    }
    ret = 0;

done:
    H5VLdataset_close(ds, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    if (dcpl >= 0)
        H5Pclose(dcpl);
    if (fspace >= 0)
        H5Sclose(fspace);
    if (space >= 0)
        H5Sclose(space);
    if (type >= 0)
        H5Tclose(type);
    return ret;
} /* end H5VL__stream_overlay_frames() */

/* Step n just committed: start covering datasets it wrote first, and give
 * every covered dataset its row for n. */
static void
H5VL__stream_overlay_step(H5VL_stream_file_state_t *fs, uint64_t n)
{
    size_t i, k;

    if (!fs || fs->is_reader || !H5VL__stream_overlay_enabled(fs))
        return;
#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm)
        return;
#endif
    if (fs->retain_max_steps > 0 || fs->retain_max_bytes > 0) {
        H5VL__stream_warn_once(fs, &fs->warned_overlay_retention, H5VL_stream_err_step_g,
                               "the /stream overlay is off while a retention policy is set: its links "
                               "would keep pruned steps alive");
        return;
    }

    /* Datasets this step wrote that the overlay has not seen yet. */
    for (i = 0; i < fs->n_path_index; i++) {
        H5VL_stream_path_steps_t *pe = &fs->path_index[i];

        if (strchr(pe->path, '@') || pe->is_link || pe->n_steps == 0 || pe->steps[pe->n_steps - 1] != n)
            continue;
        for (k = 0; k < fs->n_overlay; k++)
            if (!strcmp(fs->overlay[k].path, pe->path))
                break;
        if (k == fs->n_overlay && !H5VL__stream_overlay_start(fs, pe->path, n))
            return; /* out of memory: try again next step */
    }

    /* One row per covered dataset: a hard link to its state as of step n. */
    for (k = 0; k < fs->n_overlay; k++) {
        H5VL_stream_overlay_t  *e = &fs->overlay[k];
        H5VL_link_create_args_t args;
        H5VL_loc_params_t       loc;
        char                    target[1100], link[1200];
        uint64_t                r;

        if (e->dead || n < e->first_step || H5VL__stream_path_index_resolve(fs, e->path, n, &r) < 0)
            continue;
        if (e->growing) {
            /* Frames, not steps: only a step that wrote the dataset adds any. */
            uint64_t before = e->frames;

            if (r == n && (H5VL__stream_overlay_frames(fs, e, n) < 0 ||
                           H5VL__stream_overlay_axis(fs, e->path, before, e->frames - before, n) < 0))
                e->dead = 1;
            continue;
        }
        snprintf(target, sizeof(target), "/step/%llu%s", (unsigned long long)r, e->path);
        snprintf(link, sizeof(link), "/stream/.steps%s/%llu", e->path,
                 (unsigned long long)(n - e->first_step));

        memset(&args, 0, sizeof(args));
        args.op_type                                            = H5VL_LINK_CREATE_HARD;
        args.args.hard.curr_obj                                 = H5VL__stream_file_under(fs);
        args.args.hard.curr_loc_params.obj_type                 = H5I_FILE;
        args.args.hard.curr_loc_params.type                     = H5VL_OBJECT_BY_NAME;
        args.args.hard.curr_loc_params.loc_data.loc_by_name.name    = target;
        args.args.hard.curr_loc_params.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;
        memset(&loc, 0, sizeof(loc));
        loc.obj_type                         = H5I_FILE;
        loc.type                             = H5VL_OBJECT_BY_NAME;
        loc.loc_data.loc_by_name.name        = link;
        loc.loc_data.loc_by_name.lapl_id     = H5P_LINK_ACCESS_DEFAULT;
        if (H5VLlink_create(&args, H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id,
                            H5P_LINK_CREATE_DEFAULT, H5P_LINK_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL) < 0 ||
            H5VL__stream_overlay_axis(fs, e->path, n - e->first_step, 1, n) < 0)
            e->dead = 1; /* a missing row would end the view; stop here instead */
    }
} /* end H5VL__stream_overlay_step() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_step_flush_refresh
 *
 * Purpose:     Flush or refresh on an object that belongs to the writer's
 *              open step. The step is this connector's unit of durability:
 *              until H5Fend_step() commits it, its writes are captured in
 *              memory, not in the file. So a flush has nothing of the step's
 *              to write and succeeds, the same contract as H5Fflush() --
 *              committed steps durable, the open one not (see
 *              H5VL_FILE_FLUSH in file_specific). A refresh would reload
 *              from a file that does not yet hold the step, so it fails
 *              with a reason rather than quietly reloading an earlier
 *              step's copy.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_step_flush_refresh(int is_flush, const char *refresh_call)
{
    char msg[256];

    if (is_flush)
        return 0;
    snprintf(msg, sizeof(msg),
             "%s inside an open step has nothing to reload: the step's writes are captured, not yet in "
             "the file. Refresh after H5Fend_step()",
             refresh_call);
    H5VL_STREAM_ERR(H5VL_stream_err_step_g, msg);
    return -1;
} /* end H5VL__stream_step_flush_refresh() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_specific
 *
 * Purpose:     Specific operation on a dataset
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_dataset_specific_impl(void *obj, H5VL_dataset_specific_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    hid_t                under_vol_id;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM H5Dspecific\n");
#endif

    /* Flush and refresh inside an open step, on a dataset created in it (a
     * placeholder) or on a live one being captured (below): see
     * H5VL__stream_step_flush_refresh(). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER &&
        (args->op_type == H5VL_DATASET_FLUSH || args->op_type == H5VL_DATASET_REFRESH))
        return H5VL__stream_step_flush_refresh(args->op_type == H5VL_DATASET_FLUSH, "H5Drefresh()");

    /* H5Dset_extent() on a dataset created in this step: the extent it will
     * be created with is the pending entry's space, which nothing reads
     * until the step commits (manifest, schema and replay all take it
     * then), and H5Dget_space() already answers from it -- so resizing is
     * resizing that space. The create-empty-then-extend pattern of every
     * NeXus detector writer (examples/detector_pipeline) needs it. Growing
     * only: a write already staged against the larger extent would fall
     * outside a shrunken one at replay. */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER && args->op_type == H5VL_DATASET_SET_EXTENT) {
        H5VL_stream_pending_entry_t *e    = &o->file_state->pending[o->pending_index];
        const hsize_t               *size = args->args.set_extent.size;
        hsize_t                      dims[H5S_MAX_RANK], maxdims[H5S_MAX_RANK];
        int                          rank, d;

        if ((rank = H5Sget_simple_extent_dims(e->space_id, dims, maxdims)) < 0)
            return -1;
        for (d = 0; d < rank; d++) {
            if (size[d] < dims[d])
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_capture_g,
                                     "shrinking a dataset created in the open step is not supported; "
                                     "only growing it",
                                     -1);
            if (maxdims[d] != H5S_UNLIMITED && size[d] > maxdims[d])
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_capture_g, "new extent exceeds the dataset's maximum", -1);
        }
        return H5Sset_extent_simple(e->space_id, rank, size, maxdims) < 0 ? -1 : 0;
    }

    /* Any other operation on a not-yet-real object (none today: set_extent,
     * flush and refresh are the only dataset-specific ones). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER)
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_capture_g,
                             "not supported on a dataset created in the open step", -1);

    /* H5Dset_extent() on a LIVE dataset being captured into an open step --
     * the same predicate H5VL_stream_dataset_write() uses to decide
     * whether a write belongs to the step. under_object here is not "the
     * dataset" in any general sense: once a placeholder first materializes,
     * H5VL__stream_replay_manifest() rewires under_object to point at THAT
     * step's own real /step/<n>/ object and never moves it again -- every
     * later step captures its own separate synthesized copy instead
     * (H5VL__stream_step_create_index()), leaving the original handle
     * permanently aimed at the first step's committed storage.
     *
     * Calling H5Dset_extent() straight through -- the unconditional
     * passthrough this function used to be -- reaches that first step's
     * real object and mutates it in place, silently, after the fact.
     * Measured directly: a dataset extended and appended to across N steps
     * through one handle (the ordinary ADIOS2-style growing-array pattern)
     * left step 0's own copy holding the FINAL extent rather than the
     * extent it had when step 0 committed. Fixed the same way a write to
     * this same live object already is: defer, don't touch the real
     * object. This handle's own pending_resize_space records the new shape
     * instead; H5VL_stream_dataset_get()'s GET_SPACE override makes
     * H5Dget_space() reflect it immediately (matching plain HDF5's
     * contract for H5Dset_extent), and H5VL__stream_step_create_index()
     * uses it -- instead of querying the real, never-actually-resized
     * object -- when this step's own write synthesizes its own copy. */
    if (H5VL__stream_dset_capture(o)) {
        if (args->op_type == H5VL_DATASET_FLUSH || args->op_type == H5VL_DATASET_REFRESH)
            /* Not passed through: under_object is an earlier step's
             * committed copy, so a refresh would reload the wrong object.
             * See H5VL__stream_step_flush_refresh(). */
            return H5VL__stream_step_flush_refresh(args->op_type == H5VL_DATASET_FLUSH, "H5Drefresh()");
        if (args->op_type != H5VL_DATASET_SET_EXTENT)
            return -1;

        {
            hid_t   cur_space, new_space;
            hsize_t dims[H5S_MAX_RANK], maxdims[H5S_MAX_RANK];
            int     rank;

            if (o->pending_resize_space > 0)
                cur_space = o->pending_resize_space; /* a prior deferred resize -- build on
                                                       * it, not on the real (stale) object */
            else {
                H5VL_dataset_get_args_t gargs;

                memset(&gargs, 0, sizeof(gargs));
                gargs.op_type = H5VL_DATASET_GET_SPACE;
                if (H5VLdataset_get(o->under_object, o->under_vol_id, &gargs, dxpl_id, NULL) < 0)
                    return -1;
                cur_space = gargs.args.get_space.space_id; /* owned here; closed below */
            }

            if ((rank = H5Sget_simple_extent_ndims(cur_space)) < 0 ||
                H5Sget_simple_extent_dims(cur_space, dims, maxdims) < 0) {
                if (cur_space != o->pending_resize_space)
                    H5Sclose(cur_space);
                return -1;
            }
            /* maxdims carries forward (e.g. H5S_UNLIMITED) so a later query
             * for "can this be resized again" still answers correctly; only
             * dims -- this call's actual new extent -- changes. */
            new_space = H5Scopy(cur_space);
            if (cur_space != o->pending_resize_space)
                H5Sclose(cur_space);
            if (new_space < 0 ||
                H5Sset_extent_simple(new_space, rank, args->args.set_extent.size, maxdims) < 0) {
                if (new_space >= 0)
                    H5Sclose(new_space);
                return -1;
            }

            if (o->pending_resize_space > 0)
                H5Sclose(o->pending_resize_space);
            o->pending_resize_space = new_space;

            return 0;
        }
    }

    /* Save copy of underlying VOL connector ID, in case of
     * 'refresh' operation destroying the current object
     */
    under_vol_id = o->under_vol_id;

    ret_value = H5VLdataset_specific(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    return ret_value;
} /* end H5VL__stream_dataset_specific_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static herr_t
H5VL_stream_dataset_specific(void *obj, H5VL_dataset_specific_args_t *args, hid_t dxpl_id, void **req)
{
    herr_t ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_dataset_specific_impl(obj, args, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_dataset_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_optional
 *
 * Purpose:     Perform a connector-specific operation on a dataset
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_dataset_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATASET Optional\n");
#endif

    /* M2: not supported against a placeholder -- a documented gap, not part
     * of the M2 exit-gate matrix (this is also where filtered-chunk
     * passthrough, H5Dread_chunk2/H5Dwrite_chunk, would eventually hook in
     * for a live object). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER)
        return -1;

    ret_value = H5VLdataset_optional(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_dataset_optional() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_dataset_close
 *
 * Purpose:     Closes a dataset.
 *
 * Return:      Success:    0
 *              Failure:    -1, dataset not closed.
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_dataset_close(void *dset, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)dset;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATASET Close\n");
#endif

    /* M2: nothing underlying exists yet for a placeholder -- just clear the
     * pending entry's back-pointer (so end_step()'s replay doesn't try to
     * patch a wrapper that's gone) and free the wrapper. This is the
     * t_step.c-style "H5Dcreate2, H5Dwrite, H5Dclose, all inside the step"
     * pattern; closing before end_step is perfectly normal. */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER) {
        /* The step may be gone already -- H5Fclose() discards an open step
         * while this handle is still open -- and with it the pending list,
         * or the slot may now belong to another entry. */
        if (o->file_state && o->file_state->pending && o->pending_index < o->file_state->n_pending &&
            o->file_state->pending[o->pending_index].owner_wrapper == o)
            o->file_state->pending[o->pending_index].owner_wrapper = NULL;
        H5VL_stream_free_obj(o);
        return 0;
    }

    ret_value = H5VLdataset_close(o->under_object, o->under_vol_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    /* Release our wrapper, if underlying dataset was closed */
    if (ret_value >= 0)
        H5VL_stream_free_obj(o);

    return ret_value;
} /* end H5VL_stream_dataset_close() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_datatype_commit
 *
 * Purpose:     Commits a datatype inside a container.
 *
 * Return:      Success:    Pointer to datatype object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL_stream_datatype_commit(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                  hid_t type_id, hid_t lcpl_id, hid_t tcpl_id, hid_t tapl_id, hid_t dxpl_id,
                                  void **req)
{
    H5VL_stream_t *dt;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATATYPE Commit\n");
#endif

    /* Committed datatypes stay live/pass-through always, even inside a step:
     * the fixed manifest Kind enum has no value for a standalone commit, and
     * H5Tencode() serializes a type's structure regardless of committedness
     * -- a dataset's own type_enc blob already captures a committed type's
     * shape correctly with no separate entry needed for the named type. */
    under = H5VLdatatype_commit(o->under_object, loc_params, o->under_vol_id, name, type_id, lcpl_id, tcpl_id,
                                tapl_id, dxpl_id, req);
    if (under) {
        dt = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state,
                                         loc_params->type == H5VL_OBJECT_BY_SELF ? o->path : NULL, name);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        dt = NULL;

    return (void *)dt;
} /* end H5VL_stream_datatype_commit() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_datatype_open
 *
 * Purpose:     Opens a named datatype inside a container.
 *
 * Return:      Success:    Pointer to datatype object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL_stream_datatype_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                                hid_t tapl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *dt;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATATYPE Open\n");
#endif

    under = H5VLdatatype_open(o->under_object, loc_params, o->under_vol_id, name, tapl_id, dxpl_id, req);
    if (under) {
        dt = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state,
                                         loc_params->type == H5VL_OBJECT_BY_SELF ? o->path : NULL, name);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        dt = NULL;

    return (void *)dt;
} /* end H5VL_stream_datatype_open() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_datatype_get
 *
 * Purpose:     Get information about a datatype
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_datatype_get(void *dt, H5VL_datatype_get_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)dt;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATATYPE Get\n");
#endif

    ret_value = H5VLdatatype_get(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_datatype_get() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_datatype_specific
 *
 * Purpose:     Specific operations for datatypes
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_datatype_specific(void *obj, H5VL_datatype_specific_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    hid_t                under_vol_id;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATATYPE Specific\n");
#endif

    /* Save copy of underlying VOL connector ID, in case of
     * 'refresh' operation destroying the current object
     */
    under_vol_id = o->under_vol_id;

    ret_value = H5VLdatatype_specific(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    return ret_value;
} /* end H5VL_stream_datatype_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_datatype_optional
 *
 * Purpose:     Perform a connector-specific operation on a datatype
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_datatype_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATATYPE Optional\n");
#endif

    ret_value = H5VLdatatype_optional(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_datatype_optional() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_datatype_close
 *
 * Purpose:     Closes a datatype.
 *
 * Return:      Success:    0
 *              Failure:    -1, datatype not closed.
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_datatype_close(void *dt, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)dt;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM DATATYPE Close\n");
#endif

    assert(o->under_object);

    ret_value = H5VLdatatype_close(o->under_object, o->under_vol_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    /* Release our wrapper, if underlying datatype was closed */
    if (ret_value >= 0)
        H5VL_stream_free_obj(o);

    return ret_value;
} /* end H5VL_stream_datatype_close() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_file_create
 *
 * Purpose:     Creates a container using this connector
 *
 * Return:      Success:    Pointer to a file object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL_stream_file_create(const char *name, unsigned flags, hid_t fcpl_id, hid_t fapl_id, hid_t dxpl_id,
                              void **req)
{
    H5VL_stream_info_t *info;
    H5VL_stream_t      *file;
    hid_t                     under_fapl_id;
    void                     *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM FILE Create\n");
#endif

    /* Get copy of our VOL info from FAPL */
    H5Pget_vol_info(fapl_id, (void **)&info);

    /* Default the under-VOL to native when the FAPL carries no info */
    if (!info && NULL == (info = H5VL__stream_default_info()))
        return NULL;

    /* Copy the FAPL */
    under_fapl_id = H5Pcopy(fapl_id);

    /* Set the VOL ID and info for the underlying FAPL */
    H5Pset_vol(under_fapl_id, info->under_vol_id, info->under_vol_info);

    /* Open the file with the underlying VOL connector */
    under = H5VLfile_create(name, flags, fcpl_id, under_fapl_id, dxpl_id, req);
    if (under) {
        file = H5VL_stream_new_obj(under, info->under_vol_id);

        /* M2: every file gets fresh step state (refcount 1, the file
         * wrapper's own reference) and the empty root path. M3: a created
         * file is always opened for writing, never a reader -- is_reader
         * stays 0 (calloc default). file_under_object/vol_id let a wrapper
         * several levels deep route an absolute path through the file root;
         * see the M3 plan's "Critical finding #1". */
        if (file) {
            file->file_state                      = H5VL__stream_file_state_new();
            file->path                             = strdup("");
            file->file_state->file_under_object   = under;
            file->file_state->file_under_vol_id   = info->under_vol_id;
            H5VL__stream_apply_config(file->file_state, &info->config);
#ifdef H5_HAVE_PARALLEL
            H5VL__stream_detect_mpi_comm(file->file_state, fapl_id);
#endif
#ifdef VOL_STREAM_HAVE_MERCURY
            H5VL__stream_transport_start_writer(file->file_state, name);
#endif
        }

        /* An automatic step boundary opens the first step now, so every
         * write from here on is captured. Failing here fails the create or
         * open: the alternative would be writes that silently go unstreamed. */
        if (file && H5VL__stream_step_boundary(file->file_state) != H5VL_STREAM_STEP_BOUNDARY_EXPLICIT &&
            H5VL__stream_auto_begin(file) < 0) {
            H5VL_STREAM_ERR(H5VL_stream_err_step_g, "could not open the first automatic step on this file");
            H5VLfile_close(under, info->under_vol_id, dxpl_id, NULL);
            file->file_state->file_under_closed = 1;
            H5VL_stream_free_obj(file);
            file = NULL;
        }

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, info->under_vol_id);
    } /* end if */
    else
        file = NULL;

    /* Close underlying FAPL */
    H5Pclose(under_fapl_id);

    /* Release copy of our VOL info */
    H5VL_stream_info_free(info);

    return (void *)file;
} /* end H5VL_stream_file_create() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_file_open
 *
 * Purpose:     Opens a container created with this connector
 *
 * Return:      Success:    Pointer to a file object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_file_open_impl(const char *name, unsigned flags, hid_t fapl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_info_t *info;
    H5VL_stream_t      *file;
    hid_t                     under_fapl_id;
    void                     *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM FILE Open\n");
#endif

    /* Get copy of our VOL info from FAPL */
    H5Pget_vol_info(fapl_id, (void **)&info);

    /* Default the under-VOL to native when the FAPL carries no info */
    if (!info && NULL == (info = H5VL__stream_default_info()))
        return NULL;

    /* Copy the FAPL */
    under_fapl_id = H5Pcopy(fapl_id);

    /* Set the VOL ID and info for the underlying FAPL */
    H5Pset_vol(under_fapl_id, info->under_vol_id, info->under_vol_info);

    /* Open the file with the underlying VOL connector */
    under = H5VLfile_open(name, flags, under_fapl_id, dxpl_id, req);
    if (under) {
        file = H5VL_stream_new_obj(under, info->under_vol_id);

        /* M2: every file gets fresh step state (refcount 1, the file
         * wrapper's own reference) and the empty root path. M3: a file
         * opened without write access is a reader -- H5Fbegin_step() on it
         * advances a read cursor instead of starting write capture. See the
         * M3 plan's "Reader vs. writer" note. */
        if (file) {
            file->file_state                    = H5VL__stream_file_state_new();
            file->path                           = strdup("");
            file->file_state->file_under_object = under;
            file->file_state->file_under_vol_id = info->under_vol_id;
            file->file_state->is_reader         = ((flags & H5F_ACC_RDWR) == 0) ? 1 : 0;
            H5VL__stream_apply_config(file->file_state, &info->config);
#ifdef H5_HAVE_PARALLEL
            H5VL__stream_detect_mpi_comm(file->file_state, fapl_id);
#endif
#ifdef VOL_STREAM_HAVE_MERCURY
            if (file->file_state->is_reader)
                H5VL__stream_transport_start_reader(file->file_state, name);
            else
                H5VL__stream_transport_start_writer(file->file_state, name);
#endif
        }

        /* An automatic step boundary opens the first step now, so every
         * write from here on is captured. Failing here fails the create or
         * open: the alternative would be writes that silently go unstreamed. */
        if (file && H5VL__stream_step_boundary(file->file_state) != H5VL_STREAM_STEP_BOUNDARY_EXPLICIT &&
            H5VL__stream_auto_begin(file) < 0) {
            H5VL_STREAM_ERR(H5VL_stream_err_step_g, "could not open the first automatic step on this file");
            H5VLfile_close(under, info->under_vol_id, dxpl_id, NULL);
            file->file_state->file_under_closed = 1;
            H5VL_stream_free_obj(file);
            file = NULL;
        }

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, info->under_vol_id);
    } /* end if */
    else
        file = NULL;

    /* Close underlying FAPL */
    H5Pclose(under_fapl_id);

    /* Release copy of our VOL info */
    H5VL_stream_info_free(info);

    return (void *)file;
} /* end H5VL__stream_file_open_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static void *
H5VL_stream_file_open(const char *name, unsigned flags, hid_t fapl_id, hid_t dxpl_id, void **req)
{
    void * ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_file_open_impl(name, flags, fapl_id, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_file_open() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_file_get
 *
 * Purpose:     Get info about a file
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_file_get(void *file, H5VL_file_get_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)file;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM FILE Get\n");
#endif

    ret_value = H5VLfile_get(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_file_get() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_file_specific
 *
 * Purpose:     Specific operation on file
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_file_specific(void *file, H5VL_file_specific_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t       *o = (H5VL_stream_t *)file;
    H5VL_stream_t       *new_o;
    H5VL_file_specific_args_t  my_args;
    H5VL_file_specific_args_t *new_args;
    H5VL_stream_info_t  *info         = NULL;
    hid_t                      under_vol_id = -1;
    herr_t                     ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM FILE Specific\n");
#endif

    if (args->op_type == H5VL_FILE_IS_ACCESSIBLE) {
        /* Shallow copy the args */
        memcpy(&my_args, args, sizeof(my_args));

        /* Get copy of our VOL info from FAPL */
        H5Pget_vol_info(args->args.is_accessible.fapl_id, (void **)&info);

        /* Default the under-VOL to native when the FAPL carries no info */
        if (!info && NULL == (info = H5VL__stream_default_info()))
            return (-1);

        /* Keep the correct underlying VOL ID for later */
        under_vol_id = info->under_vol_id;

        /* Copy the FAPL */
        my_args.args.is_accessible.fapl_id = H5Pcopy(args->args.is_accessible.fapl_id);

        /* Set the VOL ID and info for the underlying FAPL */
        H5Pset_vol(my_args.args.is_accessible.fapl_id, info->under_vol_id, info->under_vol_info);

        /* Set argument pointer to new arguments */
        new_args = &my_args;

        /* Set object pointer for operation */
        new_o = NULL;
    } /* end else-if */
    else if (args->op_type == H5VL_FILE_DELETE) {
        /* Shallow copy the args */
        memcpy(&my_args, args, sizeof(my_args));

        /* Get copy of our VOL info from FAPL */
        H5Pget_vol_info(args->args.del.fapl_id, (void **)&info);

        /* Default the under-VOL to native when the FAPL carries no info */
        if (!info && NULL == (info = H5VL__stream_default_info()))
            return (-1);

        /* Keep the correct underlying VOL ID for later */
        under_vol_id = info->under_vol_id;

        /* Copy the FAPL */
        my_args.args.del.fapl_id = H5Pcopy(args->args.del.fapl_id);

        /* Set the VOL ID and info for the underlying FAPL */
        H5Pset_vol(my_args.args.del.fapl_id, info->under_vol_id, info->under_vol_info);

        /* Set argument pointer to new arguments */
        new_args = &my_args;

        /* Set object pointer for operation */
        new_o = NULL;
    } /* end else-if */
    else if (args->op_type == H5VL_FILE_FLUSH && args->args.flush.obj_type == H5I_FILE && o->file_state &&
             o->file_state->step_state == H5F_STEP_IN_STEP &&
             H5VL__stream_step_boundary(o->file_state) == H5VL_STREAM_STEP_BOUNDARY_FLUSH) {
        /* step_boundary=flush: this flush is a step boundary. Commit the
         * step, forward the flush over a file that now holds it, and open
         * the next step. The next one opens even when the commit failed --
         * the failed step is discarded either way, and without a step open
         * the writes after it would go to the file unstreamed. A flush
         * called on an object rather than the file takes the deferral
         * below instead, since a commit needs the file's own wrapper. */
        herr_t end_ret, flush_ret, begin_ret;

        end_ret   = H5VL__stream_auto_end(o);
        flush_ret = H5VLfile_specific(o->under_object, o->under_vol_id, args, dxpl_id, req);
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
        begin_ret = H5VL__stream_auto_begin(o);

        return (end_ret < 0 || flush_ret < 0 || begin_ret < 0) ? -1 : 0;
    }
    else if (args->op_type == H5VL_FILE_FLUSH && o->file_state && !o->file_state->is_reader &&
             o->file_state->step_state != H5F_STEP_NOT_IN_STEP) {
        /* Inside an open step the flush is deferred to the step's commit,
         * not forwarded now. Forwarding crashed: the native flush walks every
         * open dataset ID, and one created in this step has no native object
         * yet (H5VLget_object() gives it NULL, which the native code
         * dereferences). Deferring is also the better contract -- the step
         * this flush was asked during is durable as soon as it commits. */
        o->file_state->flush_after_step = 1;
        return 0;
    }
    else {
        /* H5VL_FILE_FLUSH deliberately does NOT commit an open step.
         *
         * The flush forwards below and makes everything already replayed
         * durable -- but this step's captured entries are still sitting in
         * fs->pending and are not part of that. So H5Fflush() during a step
         * succeeds over a file missing everything written since
         * H5Fbegin_step().
         *
         * That is the intended contract rather than an oversight: the step is
         * this connector's unit of durability and atomicity, and a flush that
         * committed half of one would publish a state no reader is meant to
         * observe -- the same reasoning that makes H5Fclose() discard an
         * unclosed step instead of rescuing it. Failing the call instead was
         * considered and rejected: H5Fflush() is something library and
         * framework code calls defensively, and erroring would break callers
         * doing nothing wrong.
         *
         * Documented at H5Fbegin_step() in H5VLstream.h, where a user will
         * actually meet it. H5VL_CAP_FLAG_FLUSH_REFRESH stays reported: its
         * contract is only that the calls are supported, which they are --
         * see test/t_flush_refresh.c. */

        /* Keep the correct underlying VOL ID for later */
        under_vol_id = o->under_vol_id;

        /* Set argument pointer to current arguments */
        new_args = args;

        /* Set object pointer for operation */
        new_o = o->under_object;
    } /* end else */

    ret_value = H5VLfile_specific(new_o, under_vol_id, new_args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    if (args->op_type == H5VL_FILE_IS_ACCESSIBLE) {
        /* Close underlying FAPL */
        H5Pclose(my_args.args.is_accessible.fapl_id);

        /* Release copy of our VOL info */
        H5VL_stream_info_free(info);
    } /* end else-if */
    else if (args->op_type == H5VL_FILE_DELETE) {
        /* Close underlying FAPL */
        H5Pclose(my_args.args.del.fapl_id);

        /* Release copy of our VOL info */
        H5VL_stream_info_free(info);
    } /* end else-if */
    else if (args->op_type == H5VL_FILE_REOPEN) {
        /* Wrap file struct pointer for 'reopen' operation, if we reopened one */
        if (ret_value >= 0 && *args->args.reopen.file)
            *args->args.reopen.file = H5VL_stream_new_obj(*args->args.reopen.file, under_vol_id);
    } /* end else */

    return ret_value;
} /* end H5VL_stream_file_specific() */

#ifdef VOL_STREAM_HAVE_MERCURY
/* Committed step k's manifest, read back and verified, or NULL. Free it. */
static uint8_t *
H5VL__stream_step_manifest(H5VL_stream_file_state_t *fs, uint64_t k, vs_Step_table_t *step)
{
    H5VL_loc_params_t       loc;
    H5VL_dataset_get_args_t g;
    char                    path[48];
    void                   *mds;
    hid_t                   dtype = H5I_INVALID_HID, space = H5I_INVALID_HID;
    hssize_t                n;
    uint8_t                *buf = NULL;
    int                     ok  = 0;

    memset(&loc, 0, sizeof(loc));
    loc.obj_type = H5I_FILE;
    loc.type     = H5VL_OBJECT_BY_SELF;
    snprintf(path, sizeof(path), "/step/%llu/.manifest", (unsigned long long)k);
    if (NULL == (mds = H5VLdataset_open(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, path,
                                        H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL)))
        return NULL;
    g.op_type = H5VL_DATASET_GET_TYPE;
    if (H5VLdataset_get(mds, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) >= 0) {
        dtype     = g.args.get_type.type_id;
        g.op_type = H5VL_DATASET_GET_SPACE;
        if (H5VLdataset_get(mds, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) >= 0) {
            space = g.args.get_space.space_id;
            if ((n = H5Sget_simple_extent_npoints(space)) > 0 && NULL != (buf = (uint8_t *)malloc((size_t)n))) {
                void *bufp = buf;

                ok = H5VLdataset_read(1, &mds, fs->file_under_vol_id, &dtype, &space, &space,
                                      H5P_DATASET_XFER_DEFAULT, &bufp, NULL) >= 0 &&
                     vs_Step_verify_as_root(buf, (size_t)n) == 0 && NULL != (*step = vs_Step_as_root(buf));
            }
        }
    }
    if (dtype >= 0)
        H5Tclose(dtype);
    if (space >= 0)
        H5Sclose(space);
    H5VLdataset_close(mds, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    if (!ok) {
        free(buf);
        return NULL;
    }
    return buf;
} /* end H5VL__stream_step_manifest() */

/* Backfill a variable-length object: read what step k wrote back from its
 * copy, serialize it as capture does, and push that to the one subscriber,
 * flagged as serialized -- the live push's form. An attribute goes whole; a
 * dataset goes one DsetWrite selection at a time, and only a selection that
 * is one flat run, as live (the serialized elements must be in the order of
 * the range the push names). */
static void
H5VL__stream_backfill_vl(H5VL_stream_file_state_t *fs, uint64_t member, const char *path, uint64_t k, void *obj,
                         int is_attr, hid_t mtype, hid_t space, vs_Step_table_t step, int vl_kind)
{
    uint8_t *tenc = NULL, *senc = NULL;
    size_t   tlen = 0, slen = 0, esize = H5Tget_size(mtype);
    hssize_t n;

    H5VL__stream_encode_type(mtype, &tenc, &tlen);
    H5VL__stream_encode_space(space, &senc, &slen);

    if (is_attr) {
        void    *buf = NULL;
        uint8_t *ser = NULL;
        size_t   slen2 = 0;

        if ((n = H5Sget_simple_extent_npoints(space)) > 0 && NULL != (buf = calloc((size_t)n, esize)) &&
            H5VLattr_read(obj, fs->file_under_vol_id, mtype, buf, H5P_DATASET_XFER_DEFAULT, NULL) >= 0) {
            if (H5VL__stream_vl_serialize(buf, (size_t)n, mtype, vl_kind, &ser, &slen2) >= 0 && ser) {
                vs_tr_writer_push_opaque_to(fs->transport, member, k, path, ser, (uint64_t)slen2, 0, (uint64_t)n,
                                            tenc, (uint64_t)tlen, senc, (uint64_t)slen, VS_TR_DELIVERY_VL_SERIALIZED);
                vs_tr_writer_release_sources(fs->transport); /* ser is freed next */
            }
            H5Treclaim(mtype, space, H5P_DEFAULT, buf);
        }
        free(ser);
        free(buf);
    }
    else if (step) {
        vs_Entry_vec_t entries = vs_Step_entries(step);
        size_t         ne = entries ? vs_Entry_vec_len(entries) : 0, i;

        for (i = 0; i < ne; i++) {
            vs_Entry_table_t        e = vs_Entry_vec_at(entries, i);
            flatbuffers_uint8_vec_t sp;
            H5VL_stream_flat_run_t  run;
            hid_t                   sel, mem = H5I_INVALID_HID;
            hsize_t                 nm;
            void                   *buf = NULL;
            uint8_t                *ser = NULL;
            size_t                  slen2 = 0;

            if (vs_Entry_kind(e) != vs_Kind_DsetWrite || !vs_Entry_path(e) || strcmp(vs_Entry_path(e), path) ||
                NULL == (sp = vs_Entry_space_enc(e)) || (sel = H5Sdecode(sp)) < 0)
                continue;
            if ((n = H5Sget_select_npoints(sel)) > 0 && H5VL__stream_space_flat_runs(sel, &run, 1) == 1 &&
                (nm = (hsize_t)n, (mem = H5Screate_simple(1, &nm, NULL)) >= 0) &&
                NULL != (buf = calloc((size_t)n, esize)) &&
                H5VLdataset_read(1, &obj, fs->file_under_vol_id, &mtype, &mem, &sel, H5P_DATASET_XFER_DEFAULT,
                                 &buf, NULL) >= 0) {
                if (H5VL__stream_vl_serialize(buf, (size_t)n, mtype, vl_kind, &ser, &slen2) >= 0 && ser) {
                    vs_tr_writer_push_opaque_to(fs->transport, member, k, path, ser, (uint64_t)slen2, run.start,
                                                run.count, tenc, (uint64_t)tlen, senc, (uint64_t)slen,
                                                VS_TR_DELIVERY_VL_SERIALIZED);
                    vs_tr_writer_release_sources(fs->transport); /* ser is freed next */
                }
                H5Treclaim(mtype, mem, H5P_DEFAULT, buf);
            }
            free(ser);
            free(buf);
            if (mem >= 0)
                H5Sclose(mem);
            H5Sclose(sel);
        }
    }
    free(tenc);
    free(senc);
} /* end H5VL__stream_backfill_vl() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_backfill_one
 *
 * Purpose:     Push one path's value at committed step k to one subscriber,
 *              read back from this writer's own /step/<k>/ copy. A dataset
 *              sends what step k wrote -- each of its DsetWrite selections in
 *              the step's manifest, one push per contiguous run, as the live
 *              push did -- not the whole copy: for a dataset growing in N-D,
 *              the copy's other rows are fill (carry-forward is 1-D only),
 *              and sent as data they would overwrite earlier frames. Without
 *              a readable manifest, or for a selection too fragmented to
 *              send as runs, it goes whole. An attribute ("/T@scale") goes
 *              whole. A variable-length object goes serialized, as the live
 *              push sends it (H5VL__stream_backfill_vl()).
 *              Best-effort: a failure leaves that step without this path,
 *              which the subscriber sees exactly as a lost push.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_backfill_one(H5VL_stream_file_state_t *fs, uint64_t member, const char *path, uint64_t k,
                          vs_Step_table_t step)
{
    const char       *at = strchr(path, '@');
    char              full[1024];
    H5VL_loc_params_t loc;
    void             *obj = NULL;
    hid_t             ftype = H5I_INVALID_HID, mtype = H5I_INVALID_HID, space = H5I_INVALID_HID;
    hssize_t          n     = 0;
    size_t            esize = 0;
    void             *buf   = NULL;
    uint8_t          *tenc = NULL, *senc = NULL;
    size_t            tlen = 0, slen = 0;
    int               ok = 0;

    memset(&loc, 0, sizeof(loc));
    loc.obj_type = H5I_FILE;
    if (at) {
        snprintf(full, sizeof(full), "/step/%llu%.*s", (unsigned long long)k, (int)(at - path), path);
        loc.type                         = H5VL_OBJECT_BY_NAME;
        loc.loc_data.loc_by_name.name    = full;
        loc.loc_data.loc_by_name.lapl_id = H5P_LINK_ACCESS_DEFAULT;
        obj = H5VLattr_open(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, at + 1,
                            H5P_ATTRIBUTE_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
    }
    else {
        snprintf(full, sizeof(full), "/step/%llu%s", (unsigned long long)k, path);
        loc.type = H5VL_OBJECT_BY_SELF;
        obj      = H5VLdataset_open(H5VL__stream_file_under(fs), &loc, fs->file_under_vol_id, full,
                                    H5P_DATASET_ACCESS_DEFAULT, H5P_DATASET_XFER_DEFAULT, NULL);
    }
    if (!obj)
        return;

    if (at) {
        H5VL_attr_get_args_t g;

        g.op_type = H5VL_ATTR_GET_TYPE;
        if (H5VLattr_get(obj, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        ftype     = g.args.get_type.type_id;
        g.op_type = H5VL_ATTR_GET_SPACE;
        if (H5VLattr_get(obj, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        space = g.args.get_space.space_id;
    }
    else {
        H5VL_dataset_get_args_t g;

        g.op_type = H5VL_DATASET_GET_TYPE;
        if (H5VLdataset_get(obj, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        ftype     = g.args.get_type.type_id;
        g.op_type = H5VL_DATASET_GET_SPACE;
        if (H5VLdataset_get(obj, fs->file_under_vol_id, &g, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
        space = g.args.get_space.space_id;
    }

    if ((mtype = H5Tget_native_type(ftype, H5T_DIR_DEFAULT)) < 0)
        goto done;
    {
        int vl_kind = H5VL__stream_type_vl_kind(mtype);

        if (vl_kind != H5VL_STREAM_VL_NONE) {
            H5VL__stream_backfill_vl(fs, member, path, k, obj, at != NULL, mtype, space, step, vl_kind);
            goto done;
        }
    }
    if ((esize = H5Tget_size(mtype)) == 0 || (n = H5Sget_simple_extent_npoints(space)) <= 0 ||
        NULL == (buf = malloc((size_t)n * esize)))
        goto done;

    if (!at && step) {
        /* What step k wrote: its DsetWrite selections for this path. */
        vs_Entry_vec_t entries = vs_Step_entries(step);
        size_t         ne = entries ? vs_Entry_vec_len(entries) : 0, i;
        int            sent = 0, whole = 0;

        H5VL__stream_encode_type(mtype, &tenc, &tlen);
        H5VL__stream_encode_space(space, &senc, &slen);
        for (i = 0; i < ne && !whole; i++) {
            vs_Entry_table_t       e = vs_Entry_vec_at(entries, i);
            flatbuffers_uint8_vec_t sp;
            H5VL_stream_flat_run_t runs[H5VL_STREAM_MAX_PUSH_RUNS];
            hid_t                  sel, mem;
            hssize_t               ns;
            hsize_t                nm;
            void                  *wbuf;
            uint64_t               off = 0;
            int                    nr, r;

            if (vs_Entry_kind(e) != vs_Kind_DsetWrite || !vs_Entry_path(e) || strcmp(vs_Entry_path(e), path) ||
                NULL == (sp = vs_Entry_space_enc(e)))
                continue;
            if ((sel = H5Sdecode(sp)) < 0)
                continue;
            if ((ns = H5Sget_select_npoints(sel)) <= 0 ||
                (nr = H5VL__stream_space_flat_runs(sel, runs, H5VL_STREAM_MAX_PUSH_RUNS)) <= 0) {
                whole = ns > 0; /* too fragmented to send as runs */
                H5Sclose(sel);
                continue;
            }
            nm = (hsize_t)ns;
            if (NULL == (wbuf = malloc((size_t)ns * esize)) || (mem = H5Screate_simple(1, &nm, NULL)) < 0) {
                free(wbuf);
                H5Sclose(sel);
                continue;
            }
            /* Packed in selection order, which is the runs' ascending order. */
            if (H5VLdataset_read(1, &obj, fs->file_under_vol_id, &mtype, &mem, &sel, H5P_DATASET_XFER_DEFAULT,
                                 &wbuf, NULL) >= 0) {
                for (r = 0; r < nr; r++) {
                    vs_tr_writer_push_data_to(fs->transport, member, k, path, (uint8_t *)wbuf + off * esize,
                                              (uint64_t)esize, runs[r].start, runs[r].count, tenc, (uint64_t)tlen,
                                              senc, (uint64_t)slen);
                    off += runs[r].count;
                }
                vs_tr_writer_release_sources(fs->transport); /* wbuf is freed next */
                sent = 1;
            }
            free(wbuf);
            H5Sclose(mem);
            H5Sclose(sel);
        }
        if (!whole) {
            (void)sent; /* created but not written this step: nothing to send, as live */
            goto done;
        }
        free(tenc);
        free(senc);
        tenc = senc = NULL;
    }

    if (at) {
        if (H5VLattr_read(obj, fs->file_under_vol_id, mtype, buf, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
            goto done;
    }
    else {
        hid_t all = H5S_ALL;

        if (H5VLdataset_read(1, &obj, fs->file_under_vol_id, &mtype, &all, &all, H5P_DATASET_XFER_DEFAULT,
                             &buf, NULL) < 0)
            goto done;
    }

    H5VL__stream_encode_type(mtype, &tenc, &tlen);
    H5VL__stream_encode_space(space, &senc, &slen);
    vs_tr_writer_push_data_to(fs->transport, member, k, path, buf, (uint64_t)esize, 0, (uint64_t)n, tenc,
                              (uint64_t)tlen, senc, (uint64_t)slen);
    vs_tr_writer_release_sources(fs->transport); /* buf is freed below */
    ok = 1;

done:
    (void)ok;
    free(tenc);
    free(senc);
    free(buf);
    if (mtype >= 0)
        H5Tclose(mtype);
    if (ftype >= 0)
        H5Tclose(ftype);
    if (space >= 0)
        H5Sclose(space);
    if (at)
        H5VLattr_close(obj, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
    else
        H5VLdataset_close(obj, fs->file_under_vol_id, H5P_DATASET_XFER_DEFAULT, NULL);
} /* end H5VL__stream_backfill_one() */

/*-------------------------------------------------------------------------
 * Function:    H5VL__stream_serve_backfill
 *
 * Purpose:     Serve every pending H5Fsubscribe_from() request, on the
 *              writer's own thread -- the subscribe handler only records
 *              them, since serving one reads the file. For each subscriber,
 *              each committed step from the one it asked for: push every
 *              requested path that step wrote, then announce the step to
 *              that subscriber alone (after its pushes complete, the order
 *              the live broadcast keeps). Called before a step's own pushes
 *              begin, so a backfill never interleaves with a live step.
 *-------------------------------------------------------------------------
 */
static void
H5VL__stream_serve_backfill(H5VL_stream_file_state_t *fs)
{
    uint64_t member, from, k;
    char   **paths;
    size_t   n, i;

    if (!fs || fs->is_reader || !fs->transport)
        return;

    while (vs_tr_writer_take_backfill(fs->transport, &member, &paths, &n, &from)) {
        /* Committed steps are 0 .. physical_step-1, both at H5Fbegin_step()
         * and inside an open step. */
        for (k = from; k < fs->physical_step; k++) {
            vs_Step_table_t step = NULL;
            uint8_t        *mbuf = H5VL__stream_step_manifest(fs, k, &step);

            for (i = 0; i < n; i++) {
                uint64_t resolved;

                if (H5VL__stream_path_index_resolve(fs, paths[i], k, &resolved) >= 0 && resolved == k)
                    H5VL__stream_backfill_one(fs, member, paths[i], k, step);
            }
            free(mbuf);
            vs_tr_writer_announce_to(fs->transport, member, k, 0);
        }
        for (i = 0; i < n; i++)
            free(paths[i]);
        free(paths);
    }
} /* end H5VL__stream_serve_backfill() */
#endif /* VOL_STREAM_HAVE_MERCURY */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_file_optional
 *
 * Purpose:     Perform a connector-specific operation on a file
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_file_optional_impl(void *file, H5VL_optional_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)file;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM File Optional\n");
#endif

    /* Intercept the step operations; everything else forwards untouched.
     *
     * M2: begin_step defers subsequent dataset/attribute creates and writes
     * into file_state's pending-entry buffer (see H5VL_stream_dataset_create()
     * and friends); end_step encodes that buffer into a flatcc manifest and
     * replays it, decoded, group-based under /step/<n>/ -- see
     * H5VL__stream_replay_step() below.
     */
    if (args->op_type == H5VL_stream_op_begin_step) {
        H5VL_stream_args_begin_step_t *sargs = (H5VL_stream_args_begin_step_t *)args->args;

        if (!sargs || !o->file_state)
            return -1;

        /* M3: a reader-mode file takes an entirely different path -- advance
         * the read cursor instead of starting write capture.
         * n_logical/logical_ids/wall_time_ns are write-only and ignored here;
         * the call is reused unmodified for both roles, per dev-plan.md's
         * "borrow by default" rule -- see H5Fbegin_step()'s doc comment. */
        if (o->file_state->is_reader) {
            herr_t adv_ret = H5VL__stream_reader_advance(o->file_state, 0, 0);

#ifdef VOL_STREAM_HAVE_MERCURY
            /* M7: report progress to the writer -- only for this sequential
             * advance, never for H5Fbegin_logical_step()'s jump (see that
             * handler below), which is exactly what keeps a reader using
             * only the jump path exempt from the writer's queue-policy
             * pressure (vs_tr_writer_min_acked_step()'s comment). Best-
             * effort: a failed ack just means the writer's view of this
             * reader goes stale until the next one, not a read failure. */
            if (adv_ret == 0 && o->file_state->transport)
                vs_tr_reader_ack_step(o->file_state->transport, o->file_state->current_step);
#endif
            return adv_ret;
        }

        if (H5VL__stream_step_boundary(o->file_state) != H5VL_STREAM_STEP_BOUNDARY_EXPLICIT &&
            !o->file_state->in_auto_step_op)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "this file's steps are automatic (step_boundary is close or flush) -- the "
                                 "connector opens them itself, so H5Fbegin_step() is not used with it",
                                 -1);

#ifdef H5_HAVE_PARALLEL
        /* M6: a writer's step boundaries are collective (opt_query() already
         * declares this via H5VL_OPT_QUERY_COLLECTIVE) -- synchronize here so
         * no rank starts capturing entries for this step before every rank
         * has finished whatever it was doing after the previous one (a
         * matching barrier sits at the end of end_step() too). */
        if (o->file_state->has_comm)
            MPI_Barrier(o->file_state->comm);
#endif

        /* Nested steps are not a thing: a step is the unit of atomicity, so an
         * unclosed one is a bug in the caller rather than something to
         * silently absorb. */
        if (o->file_state->step_state != H5F_STEP_NOT_IN_STEP)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "a step is already open on this file -- steps do not nest; call "
                                 "H5Fend_step() before opening another",
                                 -1);

#ifdef VOL_STREAM_HAVE_MERCURY
        /* A late joiner's H5Fsubscribe_from(), served before this step can
         * push anything. */
        H5VL__stream_serve_backfill(o->file_state);
#endif

        /* Take our own copy of the logical ids -- the caller's array is only
         * required to live for the duration of the call. */
        free(o->file_state->logical_ids);
        o->file_state->logical_ids = NULL;
        o->file_state->n_logical   = 0;

        if (sargs->n_logical > 0) {
            if (NULL ==
                (o->file_state->logical_ids = (uint64_t *)malloc(sargs->n_logical * sizeof(uint64_t))))
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "out of memory recording the step's logical ids",
                                     -1);
            memcpy(o->file_state->logical_ids, sargs->logical_ids, sargs->n_logical * sizeof(uint64_t));
            o->file_state->n_logical = sargs->n_logical;
        }

        o->file_state->wall_time_ns = sargs->wall_time_ns;
        o->file_state->step_state   = H5F_STEP_IN_STEP;
        return 0;
    }
    else if (args->op_type == H5VL_stream_op_end_step) {
        herr_t   replay_ret;
        uint64_t committed_step, committed_wall_time_ns, committed_bytes;

        if (o->file_state && H5VL__stream_step_boundary(o->file_state) != H5VL_STREAM_STEP_BOUNDARY_EXPLICIT &&
            !o->file_state->in_auto_step_op)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "this file's steps are automatic (step_boundary is close or flush) -- they "
                                 "commit at H5Fclose() or H5Fflush(), so H5Fend_step() is not used with it",
                                 -1);
        if (!o->file_state || o->file_state->step_state != H5F_STEP_IN_STEP)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "no step is open on this file -- H5Fend_step() must be preceded by a "
                                 "matching H5Fbegin_step()",
                                 -1);

        /* Group attributes written since the last step: see
         * H5VL__stream_note_group_attr(). */
        H5VL__stream_fold_group_attrs(o->file_state);
        H5VL__stream_fold_links(o->file_state);

#ifdef VOL_STREAM_HAVE_MERCURY
        /* A backfill requested while this step was open, served before the
         * step's own pushes go out in replay below. */
        H5VL__stream_serve_backfill(o->file_state);
#endif

        o->file_state->step_state = H5F_STEP_COMMITTING;

#ifdef H5_HAVE_PARALLEL
        /* M6: every rank has finished capturing its own pending entries for
         * this step by the time it calls end_step() -- but replay below
         * makes real, collective HDF5 calls (H5Dcreate2() and friends;
         * see H5VL__stream_replay_step()'s M6 comment) that every rank in
         * the communicator must reach together, so synchronize first. */
        if (o->file_state->has_comm)
            MPI_Barrier(o->file_state->comm);
#endif

        /* M7: a no-op wrapper around the ordinary replay unless a queue
         * policy was set (H5Fset_stream_queue_policy()) -- see its comment.
         * It dispatches to the parallel or serial replay itself, so both
         * topologies get the policy.
         *
         * A parallel writer used to bypass this entirely and go straight to
         * H5VL__stream_replay_step_parallel(), which meant M7's whole
         * backpressure mechanism existed only for serial writers -- the case
         * least likely to need it. The missing piece was agreeing the lag
         * view across ranks; see H5VL__stream_queue_lag_view(). */
        replay_ret = H5VL__stream_apply_queue_policy(o);

        /* Captured before the pending buffer is discarded below, since that
         * is what zeroes it -- this step's own payload volume, which step
         * retention accounts against its max_bytes bound. */
        committed_bytes = o->file_state->pending_bytes;

#ifdef VOL_STREAM_HAVE_MERCURY
        /* M10: fold what this step wrote into the schema a live reader can
         * query, while the entries still exist -- the pending buffer is
         * discarded immediately below. Only on a step that actually
         * committed: a failed replay published nothing, so describing it
         * would be describing a step no reader can ever read. */
        if (replay_ret >= 0)
            H5VL__stream_publish_schema(o->file_state, o->file_state->physical_step);
#endif

        /* Discard the pending buffer either way: a failed replay may have
         * landed some entries and not others, and there is no partial-step
         * state worth preserving -- see the same reasoning for an unclosed
         * step at file_close(). */
        H5VL__stream_pending_discard_all(o->file_state);
        free(o->file_state->logical_ids);
        o->file_state->logical_ids = NULL;
        o->file_state->n_logical   = 0;

        /* M4: resolve this step's deferred-request completion cell (see
         * H5VL_stream_step_completion_t's comment), invoke and drain any
         * notify() callbacks queued on it, and drop file_state's own
         * reference -- any request object the application is still holding
         * onto keeps the cell alive until it waits/frees it. A fresh cell is
         * created lazily by the next step's first deferred write. */
        if (o->file_state->current_completion) {
            H5VL_stream_step_completion_t *c = o->file_state->current_completion;
            H5VL_stream_step_notify_t     *n;

            c->status = (replay_ret < 0) ? -1 : 1;

            n              = c->notify_list;
            c->notify_list = NULL;
            while (n) {
                H5VL_stream_step_notify_t *next = n->next;

                n->cb(n->ctx, (c->status > 0) ? H5VL_REQUEST_STATUS_SUCCEED : H5VL_REQUEST_STATUS_FAIL);
                free(n);
                n = next;
            }

            H5VL__stream_step_completion_decref(c);
            o->file_state->current_completion = NULL;
        }

        if (replay_ret < 0) {
            /* The step is discarded, and the next one reuses its number and
             * its /step/<n>/: remove what the failed replay made there, and
             * its path-index entries, so neither the next replay nor a reader
             * finds them. A parallel writer is left as it was -- the unlink
             * would have to be collective, and a rank failure inside a
             * commit is not handled anyway. */
#ifdef H5_HAVE_PARALLEL
            if (!o->file_state->has_comm)
#endif
            {
                H5VL__stream_unlink_step(o, o->file_state->physical_step);
                H5VL__stream_path_index_drop_step(o->file_state, o->file_state->physical_step);
            }
            o->file_state->step_state = H5F_STEP_NOT_IN_STEP;
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_manifest_g,
                                 "the step could not be committed: replaying it into the file failed (see the "
                                 "frames above), and it is discarded",
                                 -1);
        }

        committed_step          = o->file_state->physical_step;
        committed_wall_time_ns  = o->file_state->wall_time_ns;

        o->file_state->physical_step++;
        o->file_state->step_state = H5F_STEP_NOT_IN_STEP;

        /* Retention runs after the step is fully committed and counted, so a
         * pruning failure can never make a just-written step unreachable.
         * Best-effort by construction: it returns void. */
        H5VL__stream_apply_retention(o, committed_bytes);

        /* The /stream timeline view, if asked for. */
        H5VL__stream_overlay_step(o->file_state, committed_step);

#ifdef VOL_STREAM_HAVE_MERCURY
        /* Best-effort: a stalled or absent reader must not fail (or stall)
         * the writer's end_step(). Data is already durable in the file at
         * this point regardless of whether any reader is listening. */
        if (o->file_state->transport)
            vs_tr_writer_broadcast_step_ready(o->file_state->transport, committed_step,
                                               committed_wall_time_ns);
#else
        (void)committed_step;
        (void)committed_wall_time_ns;
#endif

        /* An H5Fflush() asked for during this step, now that it is committed
         * and every object in it is real. */
        if (o->file_state->flush_after_step) {
            H5VL_file_specific_args_t flush_args;

            o->file_state->flush_after_step  = 0;
            flush_args.op_type               = H5VL_FILE_FLUSH;
            flush_args.args.flush.obj_type   = H5I_FILE;
            flush_args.args.flush.scope      = H5F_SCOPE_GLOBAL;
            if (H5VLfile_specific(H5VL__stream_file_under(o->file_state), o->file_state->file_under_vol_id,
                                  &flush_args, H5P_DATASET_XFER_DEFAULT, NULL) < 0)
                H5VL_STREAM_ERR(H5VL_stream_err_step_g,
                                "the flush requested during this step failed after it committed");
        }

#ifdef H5_HAVE_PARALLEL
        /* Matches the barrier at the top of begin_step(): keeps a rank that
         * finishes end_step() from racing ahead into a collective call
         * (another begin_step(), or H5Fclose()) while a slower rank is
         * still inside replay above. */
        if (o->file_state->has_comm)
            MPI_Barrier(o->file_state->comm);
#endif

        return 0;
    }
    else if (args->op_type == H5VL_stream_op_step_status) {
        H5VL_stream_args_step_status_t *sargs = (H5VL_stream_args_step_status_t *)args->args;

        if (!sargs || !sargs->status || !o->file_state)
            return -1;

        *sargs->status = o->file_state->step_state;
#ifdef VOL_STREAM_HAVE_MERCURY
        /* A subscriber has reached the end of the stream once every writer
         * has left the group and every step it announced has been consumed.
         * Only a reader ever sees a writer announce a step, so this cannot
         * report EOS on the writer side. */
        if (o->file_state->transport && vs_tr_reader_end_of_stream(o->file_state->transport))
            *sargs->status = H5F_STEP_EOS;
#endif
        return 0;
    }
    else if (args->op_type == H5VL_stream_op_subscribe) {
        H5VL_stream_args_subscribe_t *sargs = (H5VL_stream_args_subscribe_t *)args->args;

        if (!sargs)
            return -1;

        /* Validated regardless of transport: a subscription naming a path
         * that cannot be expressed should fail where the caller made the
         * mistake. spaces[i]'s selection bounds ARE acted on (M8.5):
         * H5Sget_select_bounds()'s dimension-0 low/high become the 1-D
         * element range this subscription routes on, the general-N-D-
         * selection/H5Sselect_intersect_block case dev-plan.md's M8.5 text
         * describes remains out of scope. plists[i] (M8.5 precision), when
         * given, must be a real DCPL -- a subscription cannot request a
         * filter pipeline through anything else. */
        for (size_t i = 0; i < sargs->count; i++) {
            hid_t plist_id = sargs->plists ? sargs->plists[i] : H5P_DEFAULT;

            if (!sargs->paths[i] || sargs->paths[i][0] == '\0')
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fsubscribe(): a path is NULL or empty", -1);
            if (H5Sget_simple_extent_ndims(sargs->spaces[i]) < 0)
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                     "H5Fsubscribe(): a space is not a valid simple dataspace", -1);
            if (plist_id != H5P_DEFAULT) {
                hid_t cls = H5Pget_class(plist_id);

                if (cls < 0 || H5Pequal(cls, H5P_DATASET_CREATE) <= 0)
                    H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                         "H5Fsubscribe(): a plists entry is not a dataset creation property "
                                         "list (H5P_DEFAULT means no re-filtering)",
                                         -1);
            }
        }

        /* H5Fsubscribe_from(): the reader's first subscription, staged and
         * then released for backfill in one go -- see its doc comment. A
         * later one would leave earlier live subscriptions interleaving with
         * the backfilled steps. */
        if (sargs->start_step != UINT64_MAX) {
            if (!o->file_state || !o->file_state->is_reader)
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fsubscribe_from() is a reader-only call",
                                     -1);
#ifdef VOL_STREAM_HAVE_MERCURY
            if (!o->file_state->transport)
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                     "H5Fsubscribe_from() needs the transport -- set VOL_STREAM_NA", -1);
#else
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "this connector was built without the Mercury transport", -1);
#endif
            if (o->file_state->has_subscribed)
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                     "H5Fsubscribe_from() must be this reader's first subscription", -1);
        }

#ifdef VOL_STREAM_HAVE_MERCURY
        if (o->file_state && o->file_state->transport) {
            for (size_t i = 0; i < sargs->count; i++) {
                uint64_t sel_start = 0, sel_count = UINT64_MAX;
                hid_t    plist_id = sargs->plists ? sargs->plists[i] : H5P_DEFAULT;
                uint8_t *dcpl_enc = NULL;
                size_t   dcpl_enc_len = 0;

                uint8_t *space_enc     = NULL;
                size_t   space_enc_len = 0;

                H5VL__stream_space_1d_bounds(sargs->spaces[i], &sel_start, &sel_count);
                if (plist_id != H5P_DEFAULT)
                    H5VL__stream_encode_dcpl(plist_id, &dcpl_enc, &dcpl_enc_len);
                /* Decision #3's H5Sencode2 blob, which until now was reduced
                 * to its bounding span before it ever left the reader. The
                 * span still travels (it is the coarse filter and the
                 * fallback); this carries the selection itself so the writer
                 * can honor a non-contiguous one exactly. Best-effort: a
                 * failed encode simply leaves routing on the span. */
                H5VL__stream_encode_space(sargs->spaces[i], &space_enc, &space_enc_len);
                if (sargs->start_step != UINT64_MAX)
                    vs_tr_reader_subscribe_staged(o->file_state->transport, sargs->paths[i], sel_start,
                                                  sel_count, dcpl_enc, (uint64_t)dcpl_enc_len, space_enc,
                                                  (uint64_t)space_enc_len, sargs->start_step);
                else
                    vs_tr_reader_subscribe(o->file_state->transport, sargs->paths[i], sel_start, sel_count,
                                           dcpl_enc, (uint64_t)dcpl_enc_len, space_enc,
                                           (uint64_t)space_enc_len);
                free(dcpl_enc);
                free(space_enc);
            }
            o->file_state->has_subscribed = 1;
            if (sargs->start_step != UINT64_MAX && vs_tr_reader_release_backfill(o->file_state->transport) < 0)
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                     "the writer holds no staged subscription to backfill -- did the "
                                     "subscribe reach it?",
                                     -1);
        }
#endif
        return 0;
    }
    else if (args->op_type == H5VL_stream_op_subscribe_predicate) {
        H5VL_stream_args_subscribe_predicate_t *sargs =
            (H5VL_stream_args_subscribe_predicate_t *)args->args;

        if (!sargs || !sargs->path || sargs->path[0] == '\0' || !sargs->value)
            return -1;
        if (sargs->op > H5VL_STREAM_PRED_NE)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fsubscribe_predicate(): not a comparison operator",
                                 -1);
        /* A predicate compares against one scalar of a real datatype. That
         * the *data* turns out to be something the comparison cannot apply
         * to is discovered at push time by the writer, which then sends the
         * whole overlap (see H5VL__stream_eval_predicate()); what is
         * checkable here is only the constant the caller handed over. */
        if (H5Tget_class(sargs->type_id) == H5T_NO_CLASS)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "H5Fsubscribe_predicate(): the constant's type_id is not a datatype", -1);

#ifdef VOL_STREAM_HAVE_MERCURY
        if (o->file_state && o->file_state->transport) {
            uint8_t *pred_enc     = NULL;
            size_t   pred_enc_len = 0;
            int      rc;

            if (H5VL__stream_encode_predicate(sargs->op, sargs->type_id, sargs->value, &pred_enc,
                                               &pred_enc_len) < 0)
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                     "H5Fsubscribe_predicate(): the constant could not be encoded", -1);
            /* Unlike H5Fsubscribe(), a failure here is reported: the writer
             * answering "you never subscribed to that path" means this
             * predicate will never be applied, and silently over-sending
             * forever is worse than a visible error. */
            rc = vs_tr_reader_subscribe_predicate(o->file_state->transport, sargs->path, pred_enc,
                                                    (uint64_t)pred_enc_len);
            free(pred_enc);
            if (rc != 0)
                H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                     "no subscription for that path on the writer -- call H5Fsubscribe() first",
                                     -1);
            return 0;
        }
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "H5Fsubscribe_predicate() needs the transport -- set VOL_STREAM_NA or the FAPL's na",
                             -1);
#else
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "this connector was built without the Mercury transport", -1);
#endif
    }
    else if (args->op_type == H5VL_stream_op_begin_logical_step) {
        H5VL_stream_args_begin_logical_step_t *sargs = (H5VL_stream_args_begin_logical_step_t *)args->args;
        uint64_t                                phys;
        size_t                                  i;
        int                                      found = -1;

        if (!sargs || !o->file_state)
            return -1;
        if (!o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fbegin_logical_step() is a reader-only call", -1);
        if (!o->file_state->index_built && H5VL__stream_reader_build_index(o->file_state) < 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_manifest_g, "could not read the file's step index", -1);

        for (i = 0; i < o->file_state->n_logical_map; i++)
            if (o->file_state->logical_map[i].logical_id == sargs->logical_id) {
                phys  = o->file_state->logical_map[i].physical_step;
                found = 0;
                break;
            }
        if (found < 0) {
            char msg[128];

            snprintf(msg, sizeof(msg), "no step carries logical id %llu (see H5Fget_logical_steps())",
                     (unsigned long long)sargs->logical_id);
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, msg, -1);
        }

        return H5VL__stream_reader_advance(o->file_state, 1, phys);
    }
    else if (args->op_type == H5VL_stream_op_get_logical_steps) {
        H5VL_stream_args_get_logical_steps_t *sargs = (H5VL_stream_args_get_logical_steps_t *)args->args;

        if (!sargs || !sargs->n_logical || !o->file_state)
            return -1;
        if (!o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fget_logical_steps() is a reader-only call", -1);
        if (!o->file_state->index_built && H5VL__stream_reader_build_index(o->file_state) < 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_manifest_g, "could not read the file's step index", -1);

        if (!sargs->logical_ids) {
            *sargs->n_logical = o->file_state->n_logical_map;
            return 0;
        }
        {
            size_t n = *sargs->n_logical < o->file_state->n_logical_map ? *sargs->n_logical
                                                                          : o->file_state->n_logical_map;
            size_t i;

            for (i = 0; i < n; i++)
                sargs->logical_ids[i] = o->file_state->logical_map[i].logical_id;
            *sargs->n_logical = o->file_state->n_logical_map;
        }
        return 0;
    }
    else if (args->op_type == H5VL_stream_op_wait_step_ready) {
#ifdef VOL_STREAM_HAVE_MERCURY
        H5VL_stream_args_wait_step_ready_t *sargs = (H5VL_stream_args_wait_step_ready_t *)args->args;

        if (!sargs || !sargs->physical_step || !o->file_state)
            return -1;
        if (!o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fwait_step_ready() is a reader-only call", -1);
        if (!o->file_state->transport)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "H5Fwait_step_ready() needs the transport -- set VOL_STREAM_NA or the FAPL's na",
                                 -1);

        /* A timeout is ordinary -- polling with 0 is normal use -- so it
         * pushes no frame. */
        return (herr_t)vs_tr_reader_wait_step_ready(o->file_state->transport, sargs->timeout_ms,
                                                     sargs->physical_step, sargs->wall_time_ns);
#else
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "this connector was built without the Mercury transport", -1);
#endif
    }
    else if (args->op_type == H5VL_stream_op_ack_step) {
#ifdef VOL_STREAM_HAVE_MERCURY
        /* The same ack a sequential H5Fbegin_step() sends, for a subscriber
         * that consumes steps through H5Fwait_step_ready() instead. */
        H5VL_stream_args_ack_step_t *sargs = (H5VL_stream_args_ack_step_t *)args->args;

        if (!sargs || !o->file_state)
            return -1;
        if (!o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fack_stream_step() is a reader-only call", -1);
        if (!o->file_state->transport)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "H5Fack_stream_step() needs the transport -- set VOL_STREAM_NA or the FAPL's na",
                                 -1);
        if (vs_tr_reader_ack_step(o->file_state->transport, sargs->physical_step) < 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "the writer could not be reached to acknowledge the step (best-effort: the "
                                 "next ack corrects it)",
                                 -1);
        return 0;
#else
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "this connector was built without the Mercury transport", -1);
#endif
    }
    else if (args->op_type == H5VL_stream_op_set_queue_policy) {
        H5VL_stream_args_set_queue_policy_t *sargs = (H5VL_stream_args_set_queue_policy_t *)args->args;

        if (!sargs || !o->file_state)
            return -1;
        if (o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "H5Fset_stream_queue_policy() is a writer-only call", -1);

        o->file_state->queue_policy_set = 1;
        o->file_state->queue_policy      = sargs->policy;
        o->file_state->reserve_slots     = sargs->reserve_slots;
        return 0;
    }
    else if (args->op_type == H5VL_stream_op_subscribe_type) {
#ifdef VOL_STREAM_HAVE_MERCURY
        H5VL_stream_args_subscribe_type_t *sargs = (H5VL_stream_args_subscribe_type_t *)args->args;
        uint8_t                            *enc   = NULL;
        size_t                              enc_len = 0;
        int                                 r;

        if (!sargs || !sargs->path || !o->file_state || !o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "H5Fsubscribe_type() is a reader-only call", -1);
        if (!o->file_state->transport)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "H5Fsubscribe_type() needs the transport -- set VOL_STREAM_NA", -1);

        /* H5I_INVALID_HID clears the narrowing: send a 0-length blob, which
         * the writer treats as "restore the dataset's own type". */
        if (sargs->type_id >= 0 && H5VL__stream_encode_type(sargs->type_id, &enc, &enc_len) < 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "could not H5Tencode() the requested datatype", -1);

        r = vs_tr_reader_subscribe_type(o->file_state->transport, sargs->path, enc, (uint64_t)enc_len);
        free(enc);
        if (r < 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "no subscription for that path on the writer -- call H5Fsubscribe() first",
                                 -1);
        return 0;
#else
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "this connector was built without the Mercury transport", -1);
#endif
    }
    else if (args->op_type == H5VL_stream_op_get_bytes_pushed) {
#ifdef VOL_STREAM_HAVE_MERCURY
        H5VL_stream_args_get_bytes_pushed_t *bargs =
            (H5VL_stream_args_get_bytes_pushed_t *)args->args;

        if (!bargs || !bargs->bytes_pushed || !o->file_state || o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "H5Fget_stream_bytes_pushed() is a writer-only call", -1);
        if (!o->file_state->transport)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "H5Fget_stream_bytes_pushed() needs the transport -- set "
                                 "VOL_STREAM_NA",
                                 -1);

        *bargs->bytes_pushed = vs_tr_writer_bytes_pushed(o->file_state->transport);
        return 0;
#else
        (void)args;
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "H5Fget_stream_bytes_pushed() needs the Mercury transport, which this "
                             "build does not have",
                             -1);
#endif
    }
    else if (args->op_type == H5VL_stream_op_wait_subscribers) {
#ifdef VOL_STREAM_HAVE_MERCURY
        H5VL_stream_args_wait_subscribers_t *sargs =
            (H5VL_stream_args_wait_subscribers_t *)args->args;

        if (!sargs || !o->file_state || o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "H5Fwait_subscribers() is a writer-only call", -1);
        if (!o->file_state->transport)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "H5Fwait_subscribers() needs the transport -- set VOL_STREAM_NA", -1);

        if (vs_tr_writer_wait_subscribers(o->file_state->transport, sargs->n_expected,
                                           sargs->timeout_ms) < 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "timed out waiting for the expected subscriber count", -1);
        return 0;
#else
        (void)args;
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "this connector was built without the Mercury transport", -1);
#endif
    }
    else if (args->op_type == H5VL_stream_op_set_retention) {
        H5VL_stream_args_set_retention_t *sargs = (H5VL_stream_args_set_retention_t *)args->args;

        if (!sargs || !o->file_state || o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g,
                                 "H5Fset_stream_retention_policy() is a writer-only call", -1);

        o->file_state->retention_set    = 1;
        o->file_state->retain_max_steps = sargs->max_steps;
        o->file_state->retain_max_bytes = sargs->max_bytes;

        /* Seed the accounting with the steps already committed before this
         * call, so a policy set mid-stream bounds the whole history rather
         * than only what follows it. Their byte counts are recorded as 0 --
         * unknown without re-reading their manifests -- which biases
         * max_bytes toward keeping them. Under-counting over-retains, and
         * over-retaining is the safe direction for a bound whose failure
         * mode is deleting science. */
        if (o->file_state->physical_step > 0 && o->file_state->n_retain == 0) {
            size_t    want = (size_t)o->file_state->physical_step;
            uint64_t *seed = (uint64_t *)calloc(want, sizeof(*seed));

            if (seed) {
                free(o->file_state->retain_bytes);
                o->file_state->retain_bytes = seed;
                o->file_state->n_retain     = want;
                o->file_state->cap_retain   = want;
                o->file_state->retain_floor = 0;
            }
        }
        return 0;
    }
    else if (args->op_type == H5VL_stream_op_get_subscribed_data) {
#ifdef VOL_STREAM_HAVE_MERCURY
        H5VL_stream_args_get_subscribed_data_t *sargs =
            (H5VL_stream_args_get_subscribed_data_t *)args->args;

        if (!sargs || !sargs->physical_step || !sargs->path || !sargs->buf || !sargs->size ||
            !sargs->elem_start || !sargs->elem_count || !o->file_state)
            return -1;
        if (!o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fget_subscribed_data() is a reader-only call", -1);
        if (!o->file_state->transport)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "H5Fget_subscribed_data() needs the transport -- set VOL_STREAM_NA or the "
                                 "FAPL's na",
                                 -1);

        {
            uint64_t size64 = 0;
            uint32_t delivery = 0;
            uint8_t *dcpl_enc = NULL, *type_enc = NULL;
            uint64_t dcpl_enc_len = 0, type_enc_len = 0;
            uint32_t filter_mask = 0;
            int      r = vs_tr_reader_wait_data(o->file_state->transport, sargs->timeout_ms,
                                                  sargs->physical_step, sargs->path, sargs->buf, &size64,
                                                  sargs->elem_start, sargs->elem_count, &dcpl_enc,
                                                  &dcpl_enc_len, &type_enc, &type_enc_len, &filter_mask,
                                                  &delivery);

            *sargs->size = (size_t)size64;

            /* M8.5 precision: this push was re-filtered (see
             * H5VL__stream_refilter_for_subscriber()'s comment) -- *buf is
             * the *filtered* bytes as received, not decoded values. Reverse
             * it before handing anything back, so a caller of
             * H5Fget_subscribed_data() always gets real values regardless
             * of whether this particular push happened to be re-filtered.
             * A failed reconstruction is not fatal to an otherwise-
             * successful wait_data() -- falls back to the raw filtered
             * bytes rather than failing the call. */
            if (r == 0 && dcpl_enc_len > 0 && type_enc_len > 0 && sargs->elem_count) {
                void  *decoded     = NULL;
                size_t decoded_len = 0;

                if (H5VL__stream_unfilter_pushed_data(*sargs->buf, size64, dcpl_enc, dcpl_enc_len, type_enc,
                                                         type_enc_len, *sargs->elem_count, filter_mask,
                                                         &decoded, &decoded_len) == 0) {
                    free(*sargs->buf);
                    *sargs->buf  = decoded;
                    *sargs->size = decoded_len;
                }
                else {
                    /* This used to fall through and hand the caller the raw
                     * *filtered* bytes while still returning success, which
                     * breaks H5Fget_subscribed_data()'s documented promise
                     * that it always returns decoded values -- a caller has
                     * no way to tell the two apart, so it would read
                     * compressed bytes as data. Fail instead, and release the
                     * buffer so the caller does not have to free something it
                     * never received. */
                    free(*sargs->buf);
                    *sargs->buf  = NULL;
                    *sargs->size = 0;
                    free(*sargs->path);
                    *sargs->path = NULL;
                    r            = -1;
                }
            }

            /* A variable-length object arrives serialized: decode it into
             * one flat allocation (H5VL__stream_vl_flatten()). The marker is
             * internal and never reaches the caller's flags. */
            if (r == 0 && (delivery & VS_TR_DELIVERY_VL_SERIALIZED)) {
                void  *flat      = NULL;
                size_t flat_size = 0;

                if (H5VL__stream_vl_flatten(type_enc, (size_t)type_enc_len, (const uint8_t *)*sargs->buf,
                                            *sargs->size, *sargs->elem_count, &flat, &flat_size) == 0) {
                    free(*sargs->buf);
                    *sargs->buf  = flat;
                    *sargs->size = flat_size;
                }
                else {
                    free(*sargs->buf);
                    *sargs->buf  = NULL;
                    *sargs->size = 0;
                    free(*sargs->path);
                    *sargs->path = NULL;
                    H5VL_STREAM_ERR(H5VL_stream_err_transport_g,
                                    "a pushed variable-length object could not be decoded");
                    r = -1;
                }
            }
            if (sargs->delivery)
                *sargs->delivery = delivery & ~(uint32_t)VS_TR_DELIVERY_VL_SERIALIZED;
            free(dcpl_enc);
            free(type_enc);

            return (herr_t)r;
        }
#else
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "this connector was built without the Mercury transport", -1);
#endif
    }
    else if (args->op_type == H5VL_stream_op_get_stream_schema) {
#ifdef VOL_STREAM_HAVE_MERCURY
        H5VL_stream_args_get_stream_schema_t *sargs = (H5VL_stream_args_get_stream_schema_t *)args->args;
        uint8_t                              *blob     = NULL;
        uint64_t                               blob_len = 0;
        uint64_t                               step      = 0;
        herr_t                                 ret;

        if (!sargs || !sargs->n_vars || !sargs->vars || !o->file_state)
            return -1;
        if (!o->file_state->is_reader)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_step_g, "H5Fget_stream_schema() is a reader-only call", -1);
        if (!o->file_state->transport)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                                 "H5Fget_stream_schema() needs the transport -- set VOL_STREAM_NA or the "
                                 "FAPL's na",
                                 -1);

        /* No schema yet (the writer has committed nothing, or did not answer
         * in time) is a timeout, and callers poll: no frame. */
        if (0 != vs_tr_reader_get_schema(o->file_state->transport, sargs->timeout_ms, &step, &blob,
                                          &blob_len))
            return -1;

        /* Decoding is this side's job, not the transport's: tr_mercury.c
         * carries the blob without knowing an H5Tencode() from an
         * H5Sencode2() one, exactly as it carries every other blob in this
         * protocol. */
        ret = H5VL__stream_decode_schema(blob, (size_t)blob_len, sargs->n_vars, sargs->vars);
        free(blob);
        if (ret < 0)
            H5VL_STREAM_GOTO_ERR(H5VL_stream_err_manifest_g, "the writer's schema could not be decoded", -1);

        if (sargs->physical_step)
            *sargs->physical_step = step;
        return 0;
#else
        H5VL_STREAM_GOTO_ERR(H5VL_stream_err_transport_g,
                             "this connector was built without the Mercury transport", -1);
#endif
    }

    ret_value = H5VLfile_optional(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL__stream_file_optional_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static herr_t
H5VL_stream_file_optional(void *file, H5VL_optional_args_t *args, hid_t dxpl_id, void **req)
{
    herr_t ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_file_optional_impl(file, args, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_file_optional() */

/*-------------------------------------------------------------------------
 * Automatic step boundaries (H5VL_stream_config_t.step_boundary).
 *
 * EXPLICIT leaves steps to the application. CLOSE and FLUSH let an
 * application that never calls the step API stream as it is, the way
 * LowFive serves at a file close by default: a step opens when a
 * writer creates or opens the file, so every write from then on is
 * captured, and it commits at H5Fclose() -- and, for FLUSH, at each
 * H5Fflush() on the file, after which the next one opens.
 *
 * Both paths reuse the begin_step/end_step operations rather than a copy of
 * them, so an automatic step is exactly an explicit one: the same barriers in
 * parallel, the same replay, the same announcement to subscribers.
 *-------------------------------------------------------------------------
 */
static const char *
H5VL__stream_step_boundary_name(int boundary)
{
    switch (boundary) {
        case H5VL_STREAM_STEP_BOUNDARY_CLOSE:
            return "close";
        case H5VL_STREAM_STEP_BOUNDARY_FLUSH:
            return "flush";
        default:
            return "explicit";
    }
} /* end H5VL__stream_step_boundary_name() */

/* "explicit", "close", "flush" or the number; -1 for anything else. */
static int
H5VL__stream_step_boundary_parse(const char *s)
{
    if (!s)
        return -1;
    if (!strcmp(s, "explicit") || !strcmp(s, "0"))
        return H5VL_STREAM_STEP_BOUNDARY_EXPLICIT;
    if (!strcmp(s, "close") || !strcmp(s, "1"))
        return H5VL_STREAM_STEP_BOUNDARY_CLOSE;
    if (!strcmp(s, "flush") || !strcmp(s, "2"))
        return H5VL_STREAM_STEP_BOUNDARY_FLUSH;
    return -1;
} /* end H5VL__stream_step_boundary_parse() */

/* The file's mode: VOL_STREAM_STEP_BOUNDARY when set to a value this parses,
 * the FAPL's otherwise. Readers have no step boundaries to place. */
static int
H5VL__stream_step_boundary(const H5VL_stream_file_state_t *fs)
{
    const char *s;
    int         b;

    if (!fs || fs->is_reader)
        return H5VL_STREAM_STEP_BOUNDARY_EXPLICIT;
    if ((s = getenv("VOL_STREAM_STEP_BOUNDARY")) != NULL && (b = H5VL__stream_step_boundary_parse(s)) >= 0)
        return b;
    return fs->cfg_step_boundary;
} /* end H5VL__stream_step_boundary() */

/* Open the step a writer's next writes belong to. */
static herr_t
H5VL__stream_auto_begin(H5VL_stream_t *file)
{
    H5VL_stream_args_begin_step_t sargs;
    H5VL_optional_args_t          args;
    herr_t                        ret;

    memset(&sargs, 0, sizeof(sargs));
    args.op_type = H5VL_stream_op_begin_step;
    args.args    = &sargs;

    file->file_state->in_auto_step_op = 1;
    ret = H5VL__stream_file_optional_impl(file, &args, H5P_DATASET_XFER_DEFAULT, NULL);
    file->file_state->in_auto_step_op = 0;

    return ret;
} /* end H5VL__stream_auto_begin() */

/* Commit the open step, or drop it if nothing was written in it, so that an
 * H5Fflush() with nothing new, or the close after the last flush, does not
 * publish an empty step. Emptiness is agreed across ranks: end_step() is
 * collective, so either every rank commits or none does. A failed commit has
 * already discarded the step (see end_step()) and returns -1. */
static herr_t
H5VL__stream_auto_end(H5VL_stream_t *file)
{
    H5VL_stream_file_state_t *fs = file->file_state;
    H5VL_optional_args_t      args;
    int                       any;
    herr_t                    ret;

    any = fs->n_pending > 0 || fs->n_group_attrs > 0 || fs->current_completion != NULL;
#ifdef H5_HAVE_PARALLEL
    if (fs->has_comm) {
        int all = 0;

        MPI_Allreduce(&any, &all, 1, MPI_INT, MPI_MAX, fs->comm);
        any = all;
    }
#endif
    if (!any) {
        H5VL__stream_pending_discard_all(fs);
        free(fs->logical_ids);
        fs->logical_ids = NULL;
        fs->n_logical   = 0;
        fs->step_state  = H5F_STEP_NOT_IN_STEP;
        return 0;
    }

    args.op_type = H5VL_stream_op_end_step;
    args.args    = NULL;

    fs->in_auto_step_op = 1;
    ret = H5VL__stream_file_optional_impl(file, &args, H5P_DATASET_XFER_DEFAULT, NULL);
    fs->in_auto_step_op = 0;

    return ret;
} /* end H5VL__stream_auto_end() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_file_close
 *
 * Purpose:     Closes a file.
 *
 * Return:      Success:    0
 *              Failure:    -1, file not closed.
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_file_close(void *file, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)file;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM FILE Close\n");
#endif

    /* step_boundary=close or flush: the close is the step boundary, so the
     * open step commits here instead of being discarded below. A failed
     * commit fails the close and leaves the file open, as file_close's
     * contract says; the step is already discarded, so closing again
     * succeeds. */
    if (o->file_state && o->file_state->step_state == H5F_STEP_IN_STEP &&
        H5VL__stream_step_boundary(o->file_state) != H5VL_STREAM_STEP_BOUNDARY_EXPLICIT &&
        H5VL__stream_auto_end(o) < 0)
        return -1;

    /* M2: a step left open across a file close was never durably committed
     * -- discard it rather than leak it or replay a step nobody ended. M3:
     * a reader's H5F_STEP_READING is not an open step -- there is nothing
     * pending to discard, so it must not hit this branch. */
    if (o->file_state &&
        (o->file_state->step_state == H5F_STEP_IN_STEP || o->file_state->step_state == H5F_STEP_COMMITTING)) {
        H5VL__stream_pending_discard_all(o->file_state);
        free(o->file_state->logical_ids);
        o->file_state->logical_ids = NULL;
        o->file_state->n_logical   = 0;
        o->file_state->step_state  = H5F_STEP_NOT_IN_STEP;
    }

    ret_value = H5VLfile_close(o->under_object, o->under_vol_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    /* Release our wrapper, if underlying file was closed */
    if (ret_value >= 0) {
        /* End file_state's borrow of this object before the wrapper that owns
         * it goes away. file_state can outlive the file wrapper -- any child
         * object still open holds a reference -- and every reader resolution
         * path routes through that pointer. See H5VL__stream_file_under().
         * Sequenced before free_obj(), which is what drops the reference that
         * may free fs outright. */
        if (o->file_state)
            o->file_state->file_under_closed = 1;

        H5VL_stream_free_obj(o);
    }

    return ret_value;
} /* end H5VL_stream_file_close() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_group_create
 *
 * Purpose:     Creates a group inside a container
 *
 * Return:      Success:    Pointer to a group object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL_stream_group_create(void *obj, const H5VL_loc_params_t *loc_params, const char *name,
                               hid_t lcpl_id, hid_t gcpl_id, hid_t gapl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *group;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM GROUP Create\n");
#endif

    under = H5VLgroup_create(o->under_object, loc_params, o->under_vol_id, name, lcpl_id, gcpl_id, gapl_id,
                             dxpl_id, req);
    if (under) {
        /* Groups stay live/pass-through always, even inside a step: they
         * exist only to supply path bookkeeping for their children's
         * manifest entries (H5Pset_create_intermediate_group() rebuilds any
         * ancestor groups a replayed dataset needs). */
        group = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state,
                                            loc_params->type == H5VL_OBJECT_BY_SELF ? o->path : NULL, name);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        group = NULL;

    return (void *)group;
} /* end H5VL_stream_group_create() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_group_open
 *
 * Purpose:     Opens a group inside a container
 *
 * Return:      Success:    Pointer to a group object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL__stream_group_open_impl(void *obj, const H5VL_loc_params_t *loc_params, const char *name, hid_t gapl_id,
                             hid_t dxpl_id, void **req)
{
    H5VL_stream_t *group;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM GROUP Open\n");
#endif

    /* M3: /step/5/grp and /step/12/grp are entirely unrelated objects that
     * happen to share a name -- H5VL__stream_replay_ensure_group() never
     * shares nodes across steps -- so there is no single underlying group a
     * "logical group history" can map to. A reader-mode group open is
     * therefore virtual: path/file_state bookkeeping only, no under_object.
     * Every child open recomputes its own absolute path from this path and
     * re-resolves independently through the file (H5VL__stream_reader_open_
     * dataset()/_attr()), never through this wrapper's (nonexistent)
     * under_object. See the M3 plan's "Critical finding #1". Never fails
     * here -- a path prefix with no entry of its own (e.g. "/mesh" when only
     * "/mesh/coords" is ever an entry) is normal; resolution is deferred to
     * the eventual child open. */
    if (o->file_state && o->file_state->step_state == H5F_STEP_READING && o->path &&
        loc_params->type == H5VL_OBJECT_BY_SELF) {
        char *abs_path;

        if (NULL == (abs_path = H5VL__stream_child_path(o->path, name)))
            return NULL;
        if (NULL == (group = H5VL_stream_new_obj(NULL, o->under_vol_id))) {
            free(abs_path);
            return NULL;
        }
        group->file_state = o->file_state;
        H5VL__stream_file_state_incref(o->file_state);
        group->path       = abs_path;
        group->obj_state  = H5VL_STREAM_OBJ_READER_VIRTUAL;

        return (void *)group;
    }

    under = H5VLgroup_open(o->under_object, loc_params, o->under_vol_id, name, gapl_id, dxpl_id, req);
    if (under) {
        group = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state,
                                            loc_params->type == H5VL_OBJECT_BY_SELF ? o->path : NULL, name);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        group = NULL;

    return (void *)group;
} /* end H5VL__stream_group_open_impl() */

/* See H5VL__stream_err_begin(): buffers this callback's error frames and
 * pushes them as its last action. */
static void *
H5VL_stream_group_open(void *obj, const H5VL_loc_params_t *loc_params, const char *name, hid_t gapl_id,
                             hid_t dxpl_id, void **req)
{
    void * ret_value;

    H5VL__stream_err_begin();
    ret_value = H5VL__stream_group_open_impl(obj, loc_params, name, gapl_id, dxpl_id, req);
    H5VL__stream_err_end();

    return ret_value;
} /* end H5VL_stream_group_open() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_group_get
 *
 * Purpose:     Get info about a group
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_group_get(void *obj, H5VL_group_get_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM GROUP Get\n");
#endif

    /* M3: a reader-mode virtual group has no single underlying object to
     * report on -- see the M3 plan's "Critical finding #1". A documented
     * scope boundary, not a crash. */
    if (o->obj_state == H5VL_STREAM_OBJ_READER_VIRTUAL)
        return -1;

    ret_value = H5VLgroup_get(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_group_get() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_group_specific
 *
 * Purpose:     Specific operation on a group
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_group_specific(void *obj, H5VL_group_specific_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    hid_t                under_vol_id;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM GROUP Specific\n");
#endif

    /* A reader-mode virtual group holds nothing to flush or reload: each
     * object opened under it resolves to its own step's copy at open time. */
    if (o->obj_state == H5VL_STREAM_OBJ_READER_VIRTUAL &&
        (args->op_type == H5VL_GROUP_FLUSH || args->op_type == H5VL_GROUP_REFRESH))
        return 0;

    /* A group created in the writer's open step: see
     * H5VL__stream_step_flush_refresh(). */
    if (o->obj_state == H5VL_STREAM_OBJ_PLACEHOLDER &&
        (args->op_type == H5VL_GROUP_FLUSH || args->op_type == H5VL_GROUP_REFRESH))
        return H5VL__stream_step_flush_refresh(args->op_type == H5VL_GROUP_FLUSH, "H5Grefresh()");

    /* M3: see H5VL_stream_group_get() -- no single underlying object for a
     * reader-mode virtual group. */
    if (o->obj_state == H5VL_STREAM_OBJ_READER_VIRTUAL)
        return -1;

    /* Save copy of underlying VOL connector ID, in case of
     * 'refresh' operation destroying the current object
     */
    under_vol_id = o->under_vol_id;

    /* Unpack arguments to get at the child file pointer when mounting a file */
    if (args->op_type == H5VL_GROUP_MOUNT) {
        H5VL_group_specific_args_t vol_cb_args; /* New group specific arg struct */

        /* Set up new VOL callback arguments */
        vol_cb_args.op_type         = H5VL_GROUP_MOUNT;
        vol_cb_args.args.mount.name = args->args.mount.name;
        vol_cb_args.args.mount.child_file =
            ((H5VL_stream_t *)args->args.mount.child_file)->under_object;
        vol_cb_args.args.mount.fmpl_id = args->args.mount.fmpl_id;

        /* Re-issue 'group specific' call, using the unwrapped pieces */
        ret_value = H5VLgroup_specific(o->under_object, under_vol_id, &vol_cb_args, dxpl_id, req);
    } /* end if */
    else
        ret_value = H5VLgroup_specific(o->under_object, under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    return ret_value;
} /* end H5VL_stream_group_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_group_optional
 *
 * Purpose:     Perform a connector-specific operation on a group
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_group_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM GROUP Optional\n");
#endif

    /* M3: see H5VL_stream_group_get() -- no single underlying object for a
     * reader-mode virtual group. */
    if (o->obj_state == H5VL_STREAM_OBJ_READER_VIRTUAL)
        return -1;

    ret_value = H5VLgroup_optional(o->under_object, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_group_optional() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_group_close
 *
 * Purpose:     Closes a group.
 *
 * Return:      Success:    0
 *              Failure:    -1, group not closed.
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_group_close(void *grp, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)grp;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM H5Gclose\n");
#endif

    /* M3: a reader-mode virtual group has no underlying object to close --
     * just release the wrapper. */
    if (o->obj_state == H5VL_STREAM_OBJ_READER_VIRTUAL) {
        H5VL_stream_free_obj(o);
        return 0;
    }

    ret_value = H5VLgroup_close(o->under_object, o->under_vol_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    /* Release our wrapper, if underlying file was closed */
    if (ret_value >= 0)
        H5VL_stream_free_obj(o);

    return ret_value;
} /* end H5VL_stream_group_close() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_link_create
 *
 * Purpose:     Creates a hard / soft / UD / external link.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_link_create(H5VL_link_create_args_t *args, void *obj, const H5VL_loc_params_t *loc_params,
                              hid_t lcpl_id, hid_t lapl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o            = (H5VL_stream_t *)obj;
    hid_t                under_vol_id = -1;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM LINK Create\n");
#endif

    /* A link made in the open step goes into the step, not the live
     * namespace: see H5VL__stream_capture_link(). */
    {
        int c = H5VL__stream_capture_link(o, args, loc_params);

        if (c != 0)
            return c > 0 ? 0 : -1;
    }

    /* Try to retrieve the "under" VOL id */
    if (o)
        under_vol_id = o->under_vol_id;

    /* Fix up the link target object for hard link creation */
    if (H5VL_LINK_CREATE_HARD == args->op_type) {
        void *cur_obj = args->args.hard.curr_obj;

        /* If cur_obj is a non-NULL pointer, find its 'under object' and update the pointer */
        if (cur_obj) {
            /* Check if we still haven't set the "under" VOL ID */
            if (under_vol_id < 0)
                under_vol_id = ((H5VL_stream_t *)cur_obj)->under_vol_id;

            /* Update the object for the link target */
            args->args.hard.curr_obj = ((H5VL_stream_t *)cur_obj)->under_object;
        } /* end if */
    }     /* end if */

    ret_value = H5VLlink_create(args, (o ? o->under_object : NULL), loc_params, under_vol_id, lcpl_id,
                                lapl_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    return ret_value;
} /* end H5VL_stream_link_create() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_link_copy
 *
 * Purpose:     Renames an object within an HDF5 container and copies it to a new
 *              group.  The original name SRC is unlinked from the group graph
 *              and then inserted with the new name DST (which can specify a
 *              new path for the object) as an atomic operation. The names
 *              are interpreted relative to SRC_LOC_ID and
 *              DST_LOC_ID, which are either file IDs or group ID.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_link_copy(void *src_obj, const H5VL_loc_params_t *loc_params1, void *dst_obj,
                            const H5VL_loc_params_t *loc_params2, hid_t lcpl_id, hid_t lapl_id, hid_t dxpl_id,
                            void **req)
{
    H5VL_stream_t *o_src        = (H5VL_stream_t *)src_obj;
    H5VL_stream_t *o_dst        = (H5VL_stream_t *)dst_obj;
    hid_t                under_vol_id = -1;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM LINK Copy\n");
#endif

    /* Retrieve the "under" VOL id */
    if (o_src)
        under_vol_id = o_src->under_vol_id;
    else if (o_dst)
        under_vol_id = o_dst->under_vol_id;
    assert(under_vol_id > 0);

    ret_value =
        H5VLlink_copy((o_src ? o_src->under_object : NULL), loc_params1, (o_dst ? o_dst->under_object : NULL),
                      loc_params2, under_vol_id, lcpl_id, lapl_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    return ret_value;
} /* end H5VL_stream_link_copy() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_link_move
 *
 * Purpose:     Moves a link within an HDF5 file to a new group.  The original
 *              name SRC is unlinked from the group graph
 *              and then inserted with the new name DST (which can specify a
 *              new path for the object) as an atomic operation. The names
 *              are interpreted relative to SRC_LOC_ID and
 *              DST_LOC_ID, which are either file IDs or group ID.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_link_move(void *src_obj, const H5VL_loc_params_t *loc_params1, void *dst_obj,
                            const H5VL_loc_params_t *loc_params2, hid_t lcpl_id, hid_t lapl_id, hid_t dxpl_id,
                            void **req)
{
    H5VL_stream_t *o_src        = (H5VL_stream_t *)src_obj;
    H5VL_stream_t *o_dst        = (H5VL_stream_t *)dst_obj;
    hid_t                under_vol_id = -1;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM LINK Move\n");
#endif

    /* Retrieve the "under" VOL id */
    if (o_src)
        under_vol_id = o_src->under_vol_id;
    else if (o_dst)
        under_vol_id = o_dst->under_vol_id;
    assert(under_vol_id > 0);

    ret_value =
        H5VLlink_move((o_src ? o_src->under_object : NULL), loc_params1, (o_dst ? o_dst->under_object : NULL),
                      loc_params2, under_vol_id, lcpl_id, lapl_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    return ret_value;
} /* end H5VL_stream_link_move() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_link_get
 *
 * Purpose:     Get info about a link
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_link_get(void *obj, const H5VL_loc_params_t *loc_params, H5VL_link_get_args_t *args,
                           hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM LINK Get\n");
#endif

    ret_value = H5VLlink_get(o->under_object, loc_params, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_link_get() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_link_specific
 *
 * Purpose:     Specific operation on a link
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_link_specific(void *obj, const H5VL_loc_params_t *loc_params,
                                H5VL_link_specific_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM LINK Specific\n");
#endif

    /* A step reader asking whether a logical path exists: an object the
     * stream carries lives under /step/<k>/, not at its logical path, so
     * answer from the path index as opens resolve (a dataset, an
     * attribute's object, a link). Anything else -- a live group -- is asked
     * of the file. */
    if (args->op_type == H5VL_LINK_EXISTS && o->file_state && o->file_state->step_state == H5F_STEP_READING &&
        o->path && loc_params->type == H5VL_OBJECT_BY_NAME) {
        char    *path = H5VL__stream_abs_path(o->path, loc_params->loc_data.loc_by_name.name);
        uint64_t r;
        int      found = path && H5VL__stream_path_index_resolve(o->file_state, path, o->file_state->current_step,
                                                                 &r) >= 0;

        free(path);
        if (found) {
            *args->args.exists.exists = true;
            return 0;
        }
    }

    ret_value = H5VLlink_specific(o->under_object, loc_params, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_link_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_link_optional
 *
 * Purpose:     Perform a connector-specific operation on a link
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_link_optional(void *obj, const H5VL_loc_params_t *loc_params, H5VL_optional_args_t *args,
                                hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM LINK Optional\n");
#endif

    ret_value = H5VLlink_optional(o->under_object, loc_params, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_link_optional() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_object_open
 *
 * Purpose:     Opens an object inside a container.
 *
 * Return:      Success:    Pointer to object
 *              Failure:    NULL
 *
 *-------------------------------------------------------------------------
 */
static void *
H5VL_stream_object_open(void *obj, const H5VL_loc_params_t *loc_params, H5I_type_t *opened_type,
                              hid_t dxpl_id, void **req)
{
    H5VL_stream_t *new_obj;
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    void                *under;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM OBJECT Open\n");
#endif

    under = H5VLobject_open(o->under_object, loc_params, o->under_vol_id, opened_type, dxpl_id, req);
    if (under) {
        /* object_open() is inherently a BY_NAME/BY_IDX/BY_TOKEN entry point,
         * so the result's path is never resolvable here -- it still borrows
         * file_state (NULL parent_path yields path == NULL, per
         * H5VL__stream_new_child_obj()). */
        new_obj = H5VL__stream_new_child_obj(under, o->under_vol_id, o->file_state, NULL, NULL);

        /* Check for async request */
        if (req && *req)
            *req = H5VL_stream_new_obj(*req, o->under_vol_id);
    } /* end if */
    else
        new_obj = NULL;

    return (void *)new_obj;
} /* end H5VL_stream_object_open() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_object_copy
 *
 * Purpose:     Copies an object inside a container.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_object_copy(void *src_obj, const H5VL_loc_params_t *src_loc_params, const char *src_name,
                              void *dst_obj, const H5VL_loc_params_t *dst_loc_params, const char *dst_name,
                              hid_t ocpypl_id, hid_t lcpl_id, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o_src = (H5VL_stream_t *)src_obj;
    H5VL_stream_t *o_dst = (H5VL_stream_t *)dst_obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM OBJECT Copy\n");
#endif

    ret_value =
        H5VLobject_copy(o_src->under_object, src_loc_params, src_name, o_dst->under_object, dst_loc_params,
                        dst_name, o_src->under_vol_id, ocpypl_id, lcpl_id, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o_src->under_vol_id);

    return ret_value;
} /* end H5VL_stream_object_copy() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_object_get
 *
 * Purpose:     Get info about an object
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_object_get(void *obj, const H5VL_loc_params_t *loc_params, H5VL_object_get_args_t *args,
                             hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM OBJECT Get\n");
#endif

    ret_value = H5VLobject_get(o->under_object, loc_params, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_object_get() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_object_specific
 *
 * Purpose:     Specific operation on an object
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_object_specific(void *obj, const H5VL_loc_params_t *loc_params,
                                  H5VL_object_specific_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    hid_t                under_vol_id;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM OBJECT Specific\n");
#endif

    /* Save copy of underlying VOL connector ID, in case of
     * 'refresh' operation destroying the current object
     */
    under_vol_id = o->under_vol_id;

    /* H5Rcreate_object()/H5Rcreate_region() reach the connector as a LOOKUP
     * by name. The name is the application's logical path, which is not
     * where the object physically lives (steps land under "/step/<k>/"), so
     * passing it straight through makes the under connector report "object
     * doesn't exist". Translate, then look up against the file root -- the
     * resolved path is absolute, so it must not be resolved relative to o.
     * Falls through untranslated whenever translation does not apply, which
     * keeps every non-H5R caller of object_specific byte-identical. */
    if (args && args->op_type == H5VL_OBJECT_LOOKUP && loc_params &&
        loc_params->type == H5VL_OBJECT_BY_NAME && loc_params->loc_data.loc_by_name.name &&
        o->file_state) {
        char *resolved =
            H5VL__stream_resolve_physical_path(o->file_state, loc_params->loc_data.loc_by_name.name);

        if (resolved) {
            H5VL_loc_params_t resolved_params = *loc_params;

            resolved_params.obj_type                   = H5I_FILE;
            resolved_params.loc_data.loc_by_name.name  = resolved;

            ret_value = H5VLobject_specific(H5VL__stream_file_under(o->file_state), &resolved_params,
                                            o->file_state->file_under_vol_id, args, dxpl_id, req);
            free(resolved);

            if (req && *req)
                *req = H5VL_stream_new_obj(*req, under_vol_id);
            return ret_value;
        }
    }

    ret_value = H5VLobject_specific(o->under_object, loc_params, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, under_vol_id);

    return ret_value;
} /* end H5VL_stream_object_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_object_optional
 *
 * Purpose:     Perform a connector-specific operation for an object
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_object_optional(void *obj, const H5VL_loc_params_t *loc_params, H5VL_optional_args_t *args,
                                  hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM OBJECT Optional\n");
#endif

    ret_value = H5VLobject_optional(o->under_object, loc_params, o->under_vol_id, args, dxpl_id, req);

    /* Check for async request */
    if (req && *req)
        *req = H5VL_stream_new_obj(*req, o->under_vol_id);

    return ret_value;
} /* end H5VL_stream_object_optional() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_introspect_get_conn_cls
 *
 * Purpose:     Query the connector class.
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_introspect_get_conn_cls(void *obj, H5VL_get_conn_lvl_t lvl, const H5VL_class_t **conn_cls)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INTROSPECT GetConnCls\n");
#endif

    /* Check for querying this connector's class */
    if (H5VL_GET_CONN_LVL_CURR == lvl) {
        *conn_cls = &H5VL_stream_g;
        ret_value = 0;
    } /* end if */
    else
        ret_value = H5VLintrospect_get_conn_cls(o->under_object, o->under_vol_id, lvl, conn_cls);

    return ret_value;
} /* end H5VL_stream_introspect_get_conn_cls() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_introspect_get_cap_flags
 *
 * Purpose:     Query the capability flags for this connector and any
 *              underlying connector(s).
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_introspect_get_cap_flags(const void *_info, uint64_t *cap_flags)
{
    const H5VL_stream_info_t *info = (const H5VL_stream_info_t *)_info;
    H5VL_stream_info_t       *default_info = NULL;
    herr_t                          ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INTROSPECT GetCapFlags\n");
#endif

    /* H5Pget_vol_cap_flags() can reach here with no connector info at all --
     * e.g. after H5Pset_vol(fapl, vol_id, NULL), which is one of the two
     * natural no-info ways to use a connector documented at
     * H5VL__stream_default_info(). Default to native there, same as
     * file_create/file_open/file_specific, instead of failing a call that
     * should be harmless.
     */
    if (!info) {
        if (NULL == (default_info = H5VL__stream_default_info()))
            return -1;
        info = default_info;
    }

    if (H5Iis_valid(info->under_vol_id) <= 0) {
        /* Was a printf() to the application's stdout, inherited from the
         * template. Same reasoning as the version-mismatch diagnostic in
         * H5VL__stream_replay_manifest(): this belongs on the error stack,
         * where a caller can actually see it and an MPI job does not get one
         * copy per rank interleaved into its output. */
        H5VL_STREAM_ERR(H5VL_stream_err_maj_g, "connector info carries an invalid underlying VOL ID");
        if (default_info)
            H5VL_stream_info_free(default_info);
        return -1;
    }

    /* Invoke the query on the underlying VOL connector */
    ret_value = H5VLintrospect_get_cap_flags(info->under_vol_info, info->under_vol_id, cap_flags);

    /* Bitwise OR our capability flags in */
    if (ret_value >= 0)
        *cap_flags |= H5VL_stream_g.cap_flags;

    if (default_info)
        H5VL_stream_info_free(default_info);

    return ret_value;
} /* end H5VL_stream_introspect_get_cap_flags() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_introspect_opt_query
 *
 * Purpose:     Query if an optional operation is supported by this connector
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_introspect_opt_query(void *obj, H5VL_subclass_t cls, int opt_type, uint64_t *flags)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM INTROSPECT OptQuery\n");
#endif

    /* Answer for our own operations.  This is the substitute for a dedicated
     * streaming capability flag, which would require an HDF5 library change:
     * applications and tools can discover the step API through the existing
     * H5VLquery_optional() mechanism.
     */
    if (cls == H5VL_SUBCLS_FILE &&
        (opt_type == H5VL_stream_op_begin_step || opt_type == H5VL_stream_op_end_step)) {
        /* Step boundaries must be called by every rank, so say so here rather
         * than only in documentation. */
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_COLLECTIVE | H5VL_OPT_QUERY_MODIFY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_step_status) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_subscribe) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_MODIFY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_subscribe_predicate) {
        /* M9: same shape as subscribe -- reader-side, per-process, and it
         * changes what the writer will send rather than reading anything. */
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_MODIFY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_begin_logical_step) {
        /* Collective for forward-consistency with begin_step/end_step, in
         * anticipation of a parallel reader -- not itself exercised by M3's
         * single-process scope. */
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_COLLECTIVE | H5VL_OPT_QUERY_MODIFY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_get_logical_steps) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_wait_step_ready) {
        /* Registered either way (so H5VLquery_optional() always resolves the
         * op string), but only meaningfully usable when the connector was
         * built with Mercury and the file's transport came up -- the
         * file_optional() handler above is what actually enforces that,
         * returning -1 rather than blocking forever when it is not. */
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_ack_step) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_subscribe_type) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_MODIFY_METADATA;
        return 0;
    }

    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_wait_subscribers) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_get_bytes_pushed) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_set_retention) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_MODIFY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_set_queue_policy) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_MODIFY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_get_subscribed_data) {
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }
    else if (cls == H5VL_SUBCLS_FILE && opt_type == H5VL_stream_op_get_stream_schema) {
        /* M10: reads what the writer publishes and changes nothing, on
         * either side -- the same shape as get_subscribed_data, and
         * registered regardless of whether this build has a transport so the
         * op string always resolves. */
        *flags = H5VL_OPT_QUERY_SUPPORTED | H5VL_OPT_QUERY_QUERY_METADATA;
        return 0;
    }

    ret_value = H5VLintrospect_opt_query(o->under_object, o->under_vol_id, cls, opt_type, flags);

    return ret_value;
} /* end H5VL_stream_introspect_opt_query() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_request_wait
 *
 * Purpose:     Wait (with a timeout) for an async operation to complete
 *
 * Note:        Does NOT release the request on completion. H5ES's own
 *              H5ES__event_free() unconditionally calls the connector's
 *              request_free() on every completed event regardless of what
 *              wait() reported, via H5ES__event_completed() ->
 *              H5ES__event_free() -> H5VL_request_free() in the same
 *              H5ESwait() call. A version of this function that freed the
 *              request as soon as *status left IN_PROGRESS double-freed it
 *              here. free() is the sole place a request is released.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_request_wait(void *obj, uint64_t timeout, H5VL_request_status_t *status)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM REQUEST Wait\n");
#endif

    /* M4: a deferred write/attr-write request -- see
     * H5VL_stream_step_completion_t's comment. There is no background
     * progress to wait on: resolution only happens inside end_step(), called
     * explicitly by the application, so this is a non-blocking status check
     * regardless of timeout, exactly like the under-connector case above
     * when the underlying operation already finished. */
    if (o->obj_state == H5VL_STREAM_OBJ_DEFERRED_REQUEST) {
        (void)timeout;
        if (o->deferred_completion->status == 0)
            *status = H5VL_REQUEST_STATUS_IN_PROGRESS;
        else
            *status = (o->deferred_completion->status > 0) ? H5VL_REQUEST_STATUS_SUCCEED
                                                             : H5VL_REQUEST_STATUS_FAIL;
        return 0;
    }

    ret_value = H5VLrequest_wait(o->under_object, o->under_vol_id, timeout, status);

    return ret_value;
} /* end H5VL_stream_request_wait() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_request_notify
 *
 * Purpose:     Registers a user callback to be invoked when an asynchronous
 *              operation completes
 *
 * Note:        Releases the request, if connector callback succeeds
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_request_notify(void *obj, H5VL_request_notify_t cb, void *ctx)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM REQUEST Notify\n");
#endif

    /* M4: a deferred write/attr-write request. If the step already resolved,
     * invoke cb immediately; otherwise queue it on the completion cell --
     * end_step() drains and invokes the whole list when it resolves the
     * cell. Either way this request's own reference is dropped now: the
     * callback registration, once handed to the cell, no longer needs this
     * particular request object to survive. */
    if (o->obj_state == H5VL_STREAM_OBJ_DEFERRED_REQUEST) {
        H5VL_stream_step_completion_t *c = o->deferred_completion;

        if (c->status == 0) {
            H5VL_stream_step_notify_t *n = (H5VL_stream_step_notify_t *)malloc(sizeof(*n));

            if (!n)
                return -1;
            n->cb   = cb;
            n->ctx  = ctx;
            n->next = c->notify_list;
            c->notify_list = n;
        }
        else
            cb(ctx, (c->status > 0) ? H5VL_REQUEST_STATUS_SUCCEED : H5VL_REQUEST_STATUS_FAIL);

        H5VL__stream_deferred_request_free(o);
        return 0;
    }

    ret_value = H5VLrequest_notify(o->under_object, o->under_vol_id, cb, ctx);

    if (ret_value >= 0)
        H5VL_stream_free_obj(o);

    return ret_value;
} /* end H5VL_stream_request_notify() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_request_cancel
 *
 * Purpose:     Cancels an asynchronous operation
 *
 * Note:        Releases the request, if connector callback succeeds
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_request_cancel(void *obj, H5VL_request_status_t *status)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM REQUEST Cancel\n");
#endif

    /* M4: the payload is already captured; canceling a deferred write would
     * mean unwinding it out of the pending buffer, which nothing in M4's
     * scope needs. Report CANT_CANCEL -- a legal, honest answer -- rather
     * than pretending to support it. */
    if (o->obj_state == H5VL_STREAM_OBJ_DEFERRED_REQUEST) {
        *status = H5VL_REQUEST_STATUS_CANT_CANCEL;
        H5VL__stream_deferred_request_free(o);
        return 0;
    }

    ret_value = H5VLrequest_cancel(o->under_object, o->under_vol_id, status);

    if (ret_value >= 0)
        H5VL_stream_free_obj(o);

    return ret_value;
} /* end H5VL_stream_request_cancel() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_request_specific
 *
 * Purpose:     Specific operation on a request
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_request_specific(void *obj, H5VL_request_specific_args_t *args)
{
    H5VL_stream_t *o         = (H5VL_stream_t *)obj;
    herr_t               ret_value = -1;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM REQUEST Specific\n");
#endif

    /* M4: not supported on a deferred write/attr-write request -- wait(),
     * notify() and free() cover this request kind's whole surface. */
    if (o->obj_state == H5VL_STREAM_OBJ_DEFERRED_REQUEST)
        return -1;

    ret_value = H5VLrequest_specific(o->under_object, o->under_vol_id, args);

    return ret_value;
} /* end H5VL_stream_request_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_request_optional
 *
 * Purpose:     Perform a connector-specific operation for a request
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_request_optional(void *obj, H5VL_optional_args_t *args)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM REQUEST Optional\n");
#endif

    /* M4: not supported on a deferred write/attr-write request. */
    if (o->obj_state == H5VL_STREAM_OBJ_DEFERRED_REQUEST)
        return -1;

    ret_value = H5VLrequest_optional(o->under_object, o->under_vol_id, args);

    return ret_value;
} /* end H5VL_stream_request_optional() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_request_free
 *
 * Purpose:     Releases a request, allowing the operation to complete without
 *              application tracking
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_request_free(void *obj)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM REQUEST Free\n");
#endif

    /* M4: releases this request's reference on the step's completion cell.
     * The cell itself lives on via file_state's reference (if the step
     * hasn't ended yet) or any other request still holding it. */
    if (o->obj_state == H5VL_STREAM_OBJ_DEFERRED_REQUEST) {
        H5VL__stream_deferred_request_free(o);
        return 0;
    }

    ret_value = H5VLrequest_free(o->under_object, o->under_vol_id);

    if (ret_value >= 0)
        H5VL_stream_free_obj(o);

    return ret_value;
} /* end H5VL_stream_request_free() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_blob_put
 *
 * Purpose:     Handles the blob 'put' callback
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_blob_put(void *obj, const void *buf, size_t size, void *blob_id, void *ctx)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM BLOB Put\n");
#endif

    ret_value = H5VLblob_put(o->under_object, o->under_vol_id, buf, size, blob_id, ctx);

    return ret_value;
} /* end H5VL_stream_blob_put() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_blob_get
 *
 * Purpose:     Handles the blob 'get' callback
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_blob_get(void *obj, const void *blob_id, void *buf, size_t size, void *ctx)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM BLOB Get\n");
#endif

    ret_value = H5VLblob_get(o->under_object, o->under_vol_id, blob_id, buf, size, ctx);

    return ret_value;
} /* end H5VL_stream_blob_get() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_blob_specific
 *
 * Purpose:     Handles the blob 'specific' callback
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_blob_specific(void *obj, void *blob_id, H5VL_blob_specific_args_t *args)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM BLOB Specific\n");
#endif

    ret_value = H5VLblob_specific(o->under_object, o->under_vol_id, blob_id, args);

    return ret_value;
} /* end H5VL_stream_blob_specific() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_blob_optional
 *
 * Purpose:     Handles the blob 'optional' callback
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_blob_optional(void *obj, void *blob_id, H5VL_optional_args_t *args)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM BLOB Optional\n");
#endif

    ret_value = H5VLblob_optional(o->under_object, o->under_vol_id, blob_id, args);

    return ret_value;
} /* end H5VL_stream_blob_optional() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_token_cmp
 *
 * Purpose:     Compare two of the connector's object tokens, setting
 *              *cmp_value, following the same rules as strcmp().
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_token_cmp(void *obj, const H5O_token_t *token1, const H5O_token_t *token2, int *cmp_value)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM TOKEN Compare\n");
#endif

    /* Sanity checks */
    assert(obj);
    assert(token1);
    assert(token2);
    assert(cmp_value);

    ret_value = H5VLtoken_cmp(o->under_object, o->under_vol_id, token1, token2, cmp_value);

    return ret_value;
} /* end H5VL_stream_token_cmp() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_token_to_str
 *
 * Purpose:     Serialize the connector's object token into a string.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_token_to_str(void *obj, H5I_type_t obj_type, const H5O_token_t *token, char **token_str)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM TOKEN To string\n");
#endif

    /* Sanity checks */
    assert(obj);
    assert(token);
    assert(token_str);

    ret_value = H5VLtoken_to_str(o->under_object, obj_type, o->under_vol_id, token, token_str);

    return ret_value;
} /* end H5VL_stream_token_to_str() */

/*---------------------------------------------------------------------------
 * Function:    H5VL_stream_token_from_str
 *
 * Purpose:     Deserialize the connector's object token from a string.
 *
 * Return:      Success:    0
 *              Failure:    -1
 *
 *---------------------------------------------------------------------------
 */
static herr_t
H5VL_stream_token_from_str(void *obj, H5I_type_t obj_type, const char *token_str, H5O_token_t *token)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM TOKEN From string\n");
#endif

    /* Sanity checks */
    assert(obj);
    assert(token);
    assert(token_str);

    ret_value = H5VLtoken_from_str(o->under_object, obj_type, o->under_vol_id, token_str, token);

    return ret_value;
} /* end H5VL_stream_token_from_str() */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_optional
 *
 * Purpose:     Handles the generic 'optional' callback
 *
 * Return:      SUCCEED / FAIL
 *
 *-------------------------------------------------------------------------
 */
herr_t
H5VL_stream_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id, void **req)
{
    H5VL_stream_t *o = (H5VL_stream_t *)obj;
    herr_t               ret_value;

#ifdef ENABLE_STREAM_LOGGING
    printf("------- VOL-STREAM generic Optional\n");
#endif

    ret_value = H5VLoptional(o->under_object, o->under_vol_id, args, dxpl_id, req);

    return ret_value;
} /* end H5VL_stream_optional() */

/*-------------------------------------------------------------------------
 * Registration, plugin entry points, and the public step API.
 *
 * Everything below is vol-stream's own; the callbacks above are the adapted
 * pass-through skeleton.
 *-------------------------------------------------------------------------
 */

/*-------------------------------------------------------------------------
 * Function:    H5VL_stream_register
 *
 * Purpose:     Register the connector and cache its ID.  Only needed when the
 *              connector is linked directly; the plugin loader path used by
 *              HDF5_VOL_CONNECTOR does not call this.
 *
 * Return:      Connector ID / H5I_INVALID_HID
 *
 *-------------------------------------------------------------------------
 */
hid_t
H5VL_stream_register(void)
{
    /* Idempotent: return the cached ID if the connector is already registered. */
    if (H5VL_STREAM_g > 0 && H5Iget_type(H5VL_STREAM_g) == H5I_VOL)
        return H5VL_STREAM_g;

    if ((H5VL_STREAM_g = H5VLregister_connector(&H5VL_stream_g, H5P_DEFAULT)) < 0)
        return H5I_INVALID_HID;

    return H5VL_STREAM_g;
} /* end H5VL_stream_register() */

void
H5VL_stream_config_init(H5VL_stream_config_t *config)
{
    if (!config)
        return;
    memset(config, 0, sizeof(*config));
    config->version        = H5VL_STREAM_CONFIG_VERSION;
    config->stage_payload  = -1;
    config->bulk_threshold = -1;
    config->overlay        = -1;
    config->step_boundary  = -1;
} /* end H5VL_stream_config_init() */

herr_t
H5Pset_fapl_stream(hid_t fapl_id, const H5VL_stream_config_t *config)
{
    H5VL_stream_info_t info;
    hid_t              vol_id;
    herr_t             ret_value;

    if ((vol_id = H5VL_stream_register()) < 0)
        return -1;
    if (config && config->version != H5VL_STREAM_CONFIG_VERSION)
        return -1; /* built against a different layout of the struct */

    memset(&info, 0, sizeof(info));
    info.under_vol_id = H5VL_NATIVE;
    if (config)
        info.config = *config; /* H5Pset_vol() deep-copies it through info_copy */
    else
        H5VL_stream_config_init(&info.config);

    /* The info copy accepts only an ID the application holds a reference to,
     * which the library's own native ID is not until one is taken -- the
     * same as H5VL__stream_default_info(). */
    if (H5Iinc_ref(info.under_vol_id) < 0)
        return -1;
    ret_value = H5Pset_vol(fapl_id, vol_id, &info);
    H5Idec_ref(info.under_vol_id);

    return ret_value;
} /* end H5Pset_fapl_stream() */

/* Plugin loader entry points.  These are what make HDF5_VOL_CONNECTOR=vol-stream
 * work, and are the one piece the in-tree pass-through template does not have,
 * since it is compiled into the library rather than dlopen'd.
 */
H5PL_type_t
H5PLget_plugin_type(void)
{
    return H5PL_TYPE_VOL;
}

const void *
H5PLget_plugin_info(void)
{
    return &H5VL_stream_g;
}

/*-------------------------------------------------------------------------
 * Helper: resolve the connector ID for a file and invoke one of our
 *         registered optional operations on it.
 *-------------------------------------------------------------------------
 */
static herr_t
H5VL__stream_file_op(hid_t file_id, int op_type, void *op_args)
{
    H5VL_optional_args_t args;
    hid_t                connector_id = H5I_INVALID_HID;
    herr_t               ret_value;

    if (op_type < 0)
        return -1; /* connector never initialized, so the op is unregistered */

    /* Ask the file which connector it is using, rather than assuming ours: this
     * gives a clear failure when the call is made on a file opened natively.
     */
    if ((connector_id = H5VLget_connector_id(file_id)) < 0)
        return -1;
    /* Closed before the op, not after: every HDF5 API call clears the error
     * stack on entry, so an H5VLclose() here would erase whatever the op
     * pushed -- a failure's frames, and the non-fatal diagnostics a
     * successful call leaves for the caller (a Discard drop, for one). */
    H5VLclose(connector_id);

    args.op_type = op_type;
    args.args    = op_args;

    ret_value = H5VLfile_optional_op(file_id, &args, H5P_DEFAULT, H5ES_NONE);

    return ret_value;
} /* end H5VL__stream_file_op() */

herr_t
H5Fbegin_step(hid_t file_id, size_t n_logical, const uint64_t *logical_ids, uint64_t wall_time_ns)
{
    H5VL_stream_args_begin_step_t op_args;

    if (n_logical > 0 && !logical_ids)
        return -1;

    op_args.n_logical    = n_logical;
    op_args.logical_ids  = logical_ids;
    op_args.wall_time_ns = wall_time_ns;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_begin_step, &op_args);
} /* end H5Fbegin_step() */

herr_t
H5Fend_step(hid_t file_id)
{
    return H5VL__stream_file_op(file_id, H5VL_stream_op_end_step, NULL);
} /* end H5Fend_step() */

herr_t
H5Fstep_status(hid_t file_id, H5F_step_status_t *status)
{
    H5VL_stream_args_step_status_t op_args;

    if (!status)
        return -1;

    op_args.status = status;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_step_status, &op_args);
} /* end H5Fstep_status() */

herr_t
H5Fbegin_logical_step(hid_t file_id, uint64_t logical_id)
{
    H5VL_stream_args_begin_logical_step_t op_args;

    op_args.logical_id = logical_id;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_begin_logical_step, &op_args);
} /* end H5Fbegin_logical_step() */

herr_t
H5Fget_logical_steps(hid_t file_id, size_t *n_logical, uint64_t *logical_ids)
{
    H5VL_stream_args_get_logical_steps_t op_args;

    if (!n_logical)
        return -1;

    op_args.n_logical   = n_logical;
    op_args.logical_ids = logical_ids;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_get_logical_steps, &op_args);
} /* end H5Fget_logical_steps() */

herr_t
H5Fsubscribe(hid_t file_id, size_t count, const char *const *paths, const hid_t *spaces,
             const hid_t *plists)
{
    H5VL_stream_args_subscribe_t op_args;

    if (count > 0 && (!paths || !spaces))
        return -1;

    op_args.count      = count;
    op_args.paths      = paths;
    op_args.spaces     = spaces;
    op_args.plists     = plists;
    op_args.start_step = UINT64_MAX;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_subscribe, &op_args);
} /* end H5Fsubscribe() */

herr_t
H5Fsubscribe_from(hid_t file_id, uint64_t start_step, size_t count, const char *const *paths,
                  const hid_t *spaces, const hid_t *plists)
{
    H5VL_stream_args_subscribe_t op_args;

    if (count == 0 || !paths || !spaces)
        return -1;

    op_args.count      = count;
    op_args.paths      = paths;
    op_args.spaces     = spaces;
    op_args.plists     = plists;
    op_args.start_step = start_step == UINT64_MAX ? UINT64_MAX - 1 : start_step;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_subscribe, &op_args);
} /* end H5Fsubscribe_from() */

herr_t
H5Fsubscribe_predicate(hid_t file_id, const char *path, H5VL_stream_pred_op_t op, hid_t type_id,
                       const void *value)
{
    H5VL_stream_args_subscribe_predicate_t op_args;

    if (!path || !value)
        return -1;

    op_args.path    = path;
    op_args.op      = op;
    op_args.type_id = type_id;
    op_args.value   = value;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_subscribe_predicate, &op_args);
} /* end H5Fsubscribe_predicate() */

herr_t
H5Fwait_step_ready(hid_t file_id, uint64_t timeout_ms, uint64_t *physical_step, uint64_t *wall_time_ns)
{
    H5VL_stream_args_wait_step_ready_t op_args;

    if (!physical_step)
        return -1;

    op_args.timeout_ms    = timeout_ms;
    op_args.physical_step = physical_step;
    op_args.wall_time_ns  = wall_time_ns;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_wait_step_ready, &op_args);
} /* end H5Fwait_step_ready() */

herr_t
H5Fack_stream_step(hid_t file_id, uint64_t physical_step)
{
    H5VL_stream_args_ack_step_t op_args;

    op_args.physical_step = physical_step;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_ack_step, &op_args);
} /* end H5Fack_stream_step() */

herr_t
H5Fset_stream_queue_policy(hid_t file_id, H5VL_stream_queue_policy_t policy, uint64_t reserve_slots)
{
    H5VL_stream_args_set_queue_policy_t op_args;

    op_args.policy        = policy;
    op_args.reserve_slots = reserve_slots;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_set_queue_policy, &op_args);
} /* end H5Fset_stream_queue_policy() */

herr_t
H5Fsubscribe_type(hid_t file_id, const char *path, hid_t type_id)
{
    H5VL_stream_args_subscribe_type_t op_args;

    op_args.path    = path;
    op_args.type_id = type_id;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_subscribe_type, &op_args);
} /* end H5Fsubscribe_type() */


herr_t
H5Fwait_subscribers(hid_t file_id, uint64_t n_expected, uint64_t timeout_ms)
{
    H5VL_stream_args_wait_subscribers_t op_args;

    op_args.n_expected = n_expected;
    op_args.timeout_ms = timeout_ms;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_wait_subscribers, &op_args);
} /* end H5Fwait_subscribers() */

herr_t
H5Fget_stream_bytes_pushed(hid_t file_id, uint64_t *bytes_pushed)
{
    H5VL_stream_args_get_bytes_pushed_t op_args;

    if (!bytes_pushed)
        return -1;
    op_args.bytes_pushed = bytes_pushed;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_get_bytes_pushed, &op_args);
} /* end H5Fget_stream_bytes_pushed() */

herr_t
H5Fset_stream_retention_policy(hid_t file_id, size_t max_steps, uint64_t max_bytes)
{
    H5VL_stream_args_set_retention_t op_args;

    op_args.max_steps = max_steps;
    op_args.max_bytes = max_bytes;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_set_retention, &op_args);
} /* end H5Fset_stream_retention_policy() */

/* The transport's wire bits are the public ones; keep them from drifting. */
#ifdef VOL_STREAM_HAVE_MERCURY
typedef char H5VL__stream_delivery_bits_match
    [(VS_TR_DELIVERY_SELECTION_SPAN == H5VL_STREAM_DELIVERY_SELECTION_SPAN &&
      VS_TR_DELIVERY_PREDICATE_UNEVALUATED == H5VL_STREAM_DELIVERY_PREDICATE_UNEVALUATED &&
      VS_TR_DELIVERY_PREDICATE_SPAN == H5VL_STREAM_DELIVERY_PREDICATE_SPAN &&
      VS_TR_DELIVERY_TYPE_NATIVE == H5VL_STREAM_DELIVERY_TYPE_NATIVE)
         ? 1
         : -1];
#endif

herr_t
H5Fget_subscribed_data(hid_t file_id, uint64_t timeout_ms, uint64_t *physical_step, char **path, void **buf,
                         size_t *size, uint64_t *elem_start, uint64_t *elem_count, uint32_t *delivery_flags)
{
    H5VL_stream_args_get_subscribed_data_t op_args;

    if (delivery_flags)
        *delivery_flags = 0;
    if (!physical_step || !path || !buf || !size || !elem_start || !elem_count)
        return -1;

    op_args.timeout_ms    = timeout_ms;
    op_args.physical_step = physical_step;
    op_args.path            = path;
    op_args.buf             = buf;
    op_args.size            = size;
    op_args.elem_start     = elem_start;
    op_args.elem_count     = elem_count;
    op_args.delivery       = delivery_flags;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_get_subscribed_data, &op_args);
} /* end H5Fget_subscribed_data() */

herr_t
H5Fget_stream_schema(hid_t file_id, uint64_t timeout_ms, uint64_t *physical_step, size_t *n_vars,
                       H5F_stream_var_t **vars)
{
    H5VL_stream_args_get_stream_schema_t op_args;

    if (!n_vars || !vars)
        return -1;

    op_args.timeout_ms     = timeout_ms;
    op_args.physical_step  = physical_step;
    op_args.n_vars          = n_vars;
    op_args.vars            = vars;

    return H5VL__stream_file_op(file_id, H5VL_stream_op_get_stream_schema, &op_args);
} /* end H5Fget_stream_schema() */

herr_t
H5Ffree_stream_schema(size_t n_vars, H5F_stream_var_t *vars)
{
    size_t i;

    /* Not routed through the connector at all -- it frees memory this
     * process allocated and closes ids this process opened, neither of which
     * needs a file to still be open. A viewer that closed the stream and
     * then released its variable list is doing something reasonable. */
    if (!vars)
        return 0;

    for (i = 0; i < n_vars; i++) {
        free(vars[i].path);
        if (vars[i].type_id > 0)
            H5Tclose(vars[i].type_id);
        if (vars[i].space_id > 0)
            H5Sclose(vars[i].space_id);
    }
    free(vars);

    return 0;
} /* end H5Ffree_stream_schema() */
