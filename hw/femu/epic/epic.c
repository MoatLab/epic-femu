/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The Epic device runtime (libepic_device.so) on a black-box controller. Files
 * live in namespace 1. The vendor opcodes go to the runtime; all others keep
 * their FEMU path.
 */
#include <dlfcn.h>

#include "../bbssd/ftl.h"
#include "qemu/rcu.h"
#include "epic_device.h"

#define EPIC_IDLE_SPINS 100000

typedef struct FemuEpicJob {
    NvmeRequest  *req;      /* NULL once its queue is gone */
    int          poller;
    QTAILQ_ENTRY(FemuEpicJob) entry;
} FemuEpicJob;

typedef struct FemuEpicState {
    FemuCtrl     *n;
    QemuThread   thread;
    /*
     * Held over a submission, so a queue deletion cannot return while its
     * copies still use the queue's guest memory. Taken before lock, and never
     * by a poller.
     */
    QemuMutex    submit_lock;
    QemuMutex    lock;      /* the lists, and req of every job */
    QemuCond     cond;
    QTAILQ_HEAD(, FemuEpicJob) pending;
    QTAILQ_HEAD(, FemuEpicJob) running;
    bool         has_pending; /* atomic hint only; lock protects the lists */
    bool         stopping;
    void         *library;
    NvmeCmd      *submitting;
    const EpicDeviceOps *device;
    bool         started;
    Error        *unplug_blocker;
} FemuEpicState;

/* Protected by the BQL. Only an unconfigured library can be released. */
static bool epic_reserved;

static uint16_t epic_copy(void *host, void *buf, uint32_t len, bool to_host)
{
    FemuEpicState *s = host;

    return to_host ? dma_read_cmd(s->n, s->submitting, buf, len) :
                     dma_write_cmd(s->n, s->submitting, buf, len);
}

static void epic_submit_next(FemuEpicState *s)
{
    FemuEpicJob *job;

    QEMU_LOCK_GUARD(&s->submit_lock);
    WITH_QEMU_LOCK_GUARD(&s->lock) {
        job = QTAILQ_FIRST(&s->pending);
        if (!job) {
            return;
        }
        QTAILQ_REMOVE(&s->pending, job, entry);
        qatomic_set(&s->has_pending, !QTAILQ_EMPTY(&s->pending));
        QTAILQ_INSERT_TAIL(&s->running, job, entry);
    }
    s->submitting = &job->req->cmd;
    s->device->submit(s->submitting, job);
}

static void epic_complete(FemuEpicState *s, const EpicDeviceCompletion *done)
{
    FemuCtrl *n = s->n;
    FemuEpicJob *job = done->tag;
    struct rte_ring *ring = n->use_ftl_thread ? n->to_poller[job->poller] :
                                                n->to_ftl[job->poller];

    qemu_mutex_lock(&s->lock);
    if (job->req) {
        job->req->status = done->status;
        job->req->cqe.res64 = cpu_to_le64(done->result);
        job->req->expire_time = femu_io_now(n);
    }
    while (job->req && !s->stopping &&
           femu_ring_enqueue(ring, (void *)&job->req, 1) != 1) {
        qemu_mutex_unlock(&s->lock);
        g_usleep(100);
        qemu_mutex_lock(&s->lock);
    }
    QTAILQ_REMOVE(&s->running, job, entry);
    qemu_mutex_unlock(&s->lock);
    g_free(job);
}

static void *epic_thread(void *arg)
{
    FemuEpicState *s = arg;
    unsigned idle = 0;

    rcu_register_thread();
    s->device->start();
    while (!qatomic_read(&s->stopping)) {
        EpicDeviceCompletion done;
        EpicDeviceState state;

        if (qatomic_read(&s->has_pending)) {
            epic_submit_next(s);
        }
        state = s->device->poll(&done);
        if (state != EPIC_DEVICE_IDLE) {
            idle = 0;
            if (state == EPIC_DEVICE_COMPLETED) {
                epic_complete(s, &done);
            }
            continue;
        }
        if (++idle < EPIC_IDLE_SPINS) {
            cpu_relax();
            continue;
        }
        idle = 0;
        QEMU_LOCK_GUARD(&s->lock);
        while (QTAILQ_EMPTY(&s->pending) && !s->stopping) {
            qemu_cond_wait(&s->cond, &s->lock);
        }
    }
    rcu_unregister_thread();
    return NULL;
}

static void epic_defer(FemuCtrl *n, NvmeRequest *req, int poller)
{
    FemuEpicState *s = n->epic_state;
    FemuEpicJob *job = g_new0(FemuEpicJob, 1);

    job->req = req;
    job->poller = poller;
    QEMU_LOCK_GUARD(&s->lock);
    QTAILQ_INSERT_TAIL(&s->pending, job, entry);
    qatomic_set(&s->has_pending, true);
    qemu_cond_signal(&s->cond);
}

bool femu_epic_io(NvmeCmd *cmd, NvmeRequest *req)
{
    if (cmd->opcode < 0x80) {
        return false;
    }
    req->defer = epic_defer;
    return true;
}

/*
 * Forget the requests of one SQ, or of all (sq == NULL), with the pollers
 * paused. A call that runs goes on, and its completion is dropped.
 */
void femu_epic_drain_sq(FemuCtrl *n, NvmeSQueue *sq)
{
    FemuEpicState *s = n->epic_state;
    FemuEpicJob *job, *next;

    if (!s) {
        return;
    }
    QEMU_LOCK_GUARD(&s->submit_lock);
    QEMU_LOCK_GUARD(&s->lock);
    QTAILQ_FOREACH_SAFE(job, &s->pending, entry, next) {
        if (!sq || job->req->sq == sq) {
            QTAILQ_REMOVE(&s->pending, job, entry);
            g_free(job);
        }
    }
    qatomic_set(&s->has_pending, !QTAILQ_EMPTY(&s->pending));
    QTAILQ_FOREACH(job, &s->running, entry) {
        if (job->req && (!sq || job->req->sq == sq)) {
            job->req = NULL;
        }
    }
}

/* Redistribute the configured NAND blocks without changing raw capacity. */
static bool epic_geometry(FemuCtrl *n, const EpicDeviceOps *device,
                          Error **errp)
{
    EpicNandGeometry g;
    BbCtrlParams *p = &n->bb_params;
    g_autofree char *error = device->load_resources(n->epic_resources, &g);
    int64_t blocks, dies;

    if (error) {
        error_setg(errp, "epic: %s", error);
        return false;
    }
    if (n->configured_nchs <= 0 || n->configured_nchs > (1 << CH_BITS) ||
        n->configured_luns <= 0 || n->configured_luns > (1 << LUN_BITS) ||
        p->blks_per_pl <= 0 ||
        (int64_t)p->secsz * p->secs_per_pg != g.page_bytes) {
        error_setg(errp, "invalid FEMU geometry for Epic's %d-byte pages",
                   g.page_bytes);
        return false;
    }
    blocks = (int64_t)p->blks_per_pl * n->configured_nchs * n->configured_luns;
    dies = (int64_t)g.channels * g.dies_per_channel;
    if (dies <= 0 || blocks % dies || blocks / dies > INT_MAX) {
        error_setg(errp, "NAND blocks must divide evenly across Epic dies");
        return false;
    }
    n->configured_nchs = g.channels;
    n->configured_luns = g.dies_per_channel;
    p->blks_per_pl = blocks / dies;
    return true;
}

bool femu_epic_prepare(FemuCtrl *n, Error **errp)
{
    const EpicDeviceOps *device;
    FemuEpicState *s;
    void *library;

    if (!n->epic) {
        return true;
    }
    if (!BBSSD(n) || n->num_namespaces != 1 || n->namespace_modes ||
        nvme_ns_shared(n)) {
        error_setg(errp, "epic needs femu_mode=1 with one unshared namespace");
        return false;
    }
    /* the runtime keeps the place of namespace 1, and power_loss runs I/O late */
    if (n->ns_mgmt || n->power_loss) {
        error_setg(errp, "epic does not work with ns_mgmt or power_loss");
        return false;
    }
    if (epic_reserved) {
        error_setg(errp, "epic: a QEMU process holds one Epic device");
        return false;
    }
    /* RTLD_GLOBAL: the programs the runtime loads bind to its entries */
    library = dlopen(n->epic, RTLD_NOW | RTLD_GLOBAL);
    if (!library) {
        error_setg(errp, "epic: %s", dlerror());
        return false;
    }
    device = dlsym(library, "epic_device");
    if (!device || device->version != EPIC_DEVICE_VERSION) {
        error_setg(errp, "epic: '%s' is not libepic_device.so of version %d",
                   n->epic, EPIC_DEVICE_VERSION);
        dlclose(library);
        return false;
    }
    if (!epic_geometry(n, device, errp)) {
        dlclose(library);
        return false;
    }
    s = g_new0(FemuEpicState, 1);
    s->n = n;
    s->library = library;
    s->device = device;
    QTAILQ_INIT(&s->pending);
    QTAILQ_INIT(&s->running);
    qemu_mutex_init(&s->submit_lock);
    qemu_mutex_init(&s->lock);
    qemu_cond_init(&s->cond);
    /* Reject unplug before a request can race the first controller enable. */
    error_setg(&s->unplug_blocker, "the Epic device runtime cannot be stopped");
    qdev_add_unplug_blocker(DEVICE(n), s->unplug_blocker);
    n->epic_state = s;
    epic_reserved = true;
    return true;
}

bool femu_epic_check_namespace(FemuCtrl *n, Error **errp)
{
    if (!n->epic) {
        return true;
    }
    if (n->namespaces[0].lbaf.lbads != 9) {
        error_setg(errp, "epic needs 512-byte blocks");
        return false;
    }
    const struct ssdparams *sp = &n->namespaces[0].ssd->sp;

    if (sp->pls_per_lun != 1 || sp->onfi_cache_read || sp->gc_copyback ||
        sp->rain_parity || sp->die_parity || sp->prog_pass2_ns) {
        error_setg(errp, "Epic timing needs single-plane NAND without cached "
                   "reads, copyback, parity or two-pass programming");
        return false;
    }
    return true;
}

/*
 * Wait until the controller first becomes ready. A failed realize (including
 * a rejected PCI ROM or hotplug) must not configure the process-wide runtime.
 * The FTL and pollers have not started processing requests yet.
 */
void femu_epic_start(FemuCtrl *n)
{
    FemuEpicState *s = n->epic_state;

    if (!s || s->started) {
        return;
    }
    s->device->configure(&(EpicDeviceConfig) {
        .flash = n->mbe->logical_space,
        .flash_fd = n->mbe->shared_fd,
        .flash_bytes = n->namespaces[0].size,
        .copy = epic_copy,
        .host = s,
    });
    s->started = true;
    n->epic_timing = s->device;
    qemu_thread_create(&s->thread, "femu-epic", epic_thread, s,
                       QEMU_THREAD_JOINABLE);
}

/* Call this with the pollers stopped. */
void femu_epic_exit(FemuCtrl *n)
{
    FemuEpicState *s = n->epic_state;

    if (!s) {
        return;
    }
    if (s->started) {
        qemu_mutex_lock(&s->lock);
        qatomic_set(&s->stopping, true);
        qemu_cond_signal(&s->cond);
        qemu_mutex_unlock(&s->lock);
        qemu_thread_join(&s->thread);
        /* Runtime workers may outlive this thread. Keep the library pinned. */
    } else {
        dlclose(s->library);
        epic_reserved = false;
    }
    qdev_del_unplug_blocker(DEVICE(n), s->unplug_blocker);
    error_free(s->unplug_blocker);
    qemu_cond_destroy(&s->cond);
    qemu_mutex_destroy(&s->lock);
    qemu_mutex_destroy(&s->submit_lock);
    g_free(s);
    n->epic_state = NULL;
    n->epic_timing = NULL;
}
