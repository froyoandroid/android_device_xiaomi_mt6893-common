/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Userspace copy of the MediaTek APU midware 3.0 uapi
 * (kernel_device_modules drivers/misc/mediatek/apusys/midware/3.0/mdw_ioctl.h,
 * device enum removed to coexist with apusys_abi.h),
 * plus the dma-buf ioctls the backend needs. Sizes are pinned with static asserts
 * (LP64 / aarch64). Source of truth: the kernel header; this file is a transcription.
 *
 * Sizes are checked at compile time (static_assert). Ioctl numbers match the
 * constants libapu_mdw.so passes to ioctl():
 *   HS   0xc0284120  MEM  0xc0304121  CMD(v2 size 152) 0xc0984122  UTIL 0xc0204123
 */
#ifndef APU_MDW30_UAPI_H
#define APU_MDW30_UAPI_H

#include <stdint.h>
#include <stddef.h>
#include <linux/ioctl.h>
#include <linux/dma-buf.h> /* core copy: real uapi first, fallback below is then skipped */

#define APUSYS_MAGICNO 'A'

/* ---------------- HANDSHAKE ('A', 32) ---------------- */
enum mdw_hs_ioctl_op {
	MDW_HS_IOCTL_OP_BASIC = 0,
	MDW_HS_IOCTL_OP_DEV   = 1,
	MDW_HS_IOCTL_OP_MEM   = 2,
};

struct mdw_hs_in {
	uint32_t op;
	uint64_t flags;
	union {
		struct { uint32_t type; } dev;
		struct { uint32_t type; } mem;
	};
};

#define MDW_DEV_META_SIZE (32)

struct mdw_hs_out {
	union {
		struct {
			uint64_t version;      /* DT apu_mdw "version" (2 on chopin) */
			uint64_t dev_bitmask;  /* bit n = device type n registered */
			uint64_t mem_bitmask;  /* bit n = enum mdw_mem_type n (ap plat: only VLM) */
			uint64_t flags;
			uint32_t meta_size;    /* = 32 */
			uint32_t reserved;
		} basic;
		struct {
			uint32_t type;
			uint32_t num;          /* cores of this type */
			char meta[MDW_DEV_META_SIZE];
		} dev;
		struct {
			uint32_t type;
			uint32_t reserved;
			uint64_t start;        /* device VA */
			uint32_t size;
		} mem;
	};
};

union mdw_hs_args {
	struct mdw_hs_in in;
	struct mdw_hs_out out;
};
#define APU_MDW_IOCTL_HANDSHAKE _IOWR(APUSYS_MAGICNO, 32, union mdw_hs_args)

/* ---------------- MEM ('A', 33) ---------------- */
enum mdw_mem_ioctl_op {
	MDW_MEM_IOCTL_ALLOC      = 0,
	MDW_MEM_IOCTL_FREE       = 1,
	MDW_MEM_IOCTL_MAP        = 2,
	MDW_MEM_IOCTL_UNMAP      = 3,
	MDW_MEM_IOCTL_FLUSH      = 4, /* NOT implemented in 3.0: returns -EINVAL */
	MDW_MEM_IOCTL_INVALIDATE = 5, /* NOT implemented in 3.0: returns -EINVAL */
	MDW_MEM_IOCTL_ALLOC_FB   = 6, /* apummu DRAM fallback for VLM (rv plats) */
};

#define F_MDW_MEM_CACHEABLE   (1ULL << 0) /* alloc: mtk_mm heap, else mtk_mm-uncached */
#define F_MDW_MEM_32BIT       (1ULL << 1) /* map: 32-bit device VA (default) */
#define F_MDW_MEM_HIGHADDR    (1ULL << 2) /* map: long device VA (only if !32BIT) */
#define F_MDW_MEM_ATTR_SLC_DC (1ULL << 3)

enum mdw_mem_type {
	MDW_MEM_TYPE_MAIN       = 0, /* DRAM via dma-heap: the only type ALLOC serves on ap plat */
	MDW_MEM_TYPE_VLM        = 1, /* TCM/VLM window from reviser; HS MEM gives start/size */
	MDW_MEM_TYPE_LOCAL      = 2,
	MDW_MEM_TYPE_SYSTEM     = 3,
	MDW_MEM_TYPE_SYSTEM_ISP = 4, /* aram, not on mt6893 */
	MDW_MEM_TYPE_SYSTEM_APU = 5, /* aram, not on mt6893 */
	MDW_MEM_TYPE_MAX,
};

struct mdw_mem_in {
	uint32_t op;
	uint64_t flags;
	union {
		struct { uint32_t type; uint64_t size; uint64_t align; uint64_t flags; } alloc;
		struct { uint64_t handle; } free;
		struct { uint64_t handle; uint64_t size; uint64_t flags; uint64_t reserved; } map;
		struct { uint64_t handle; uint64_t device_va; } unmap; /* device_va 0 ok after kdm 5c7c3142 */
		struct { uint64_t handle; uint32_t offset; uint32_t size; } flush;
		struct { uint64_t handle; uint32_t offset; uint32_t size; } invalidate;
		struct { uint32_t total_vlm_size; uint32_t num_subcmds; uint64_t reserved; } alloc_fb;
	};
};

struct mdw_mem_out {
	union {
		struct { uint64_t handle; } alloc;           /* new dma-buf fd */
		struct { uint32_t type; uint64_t device_va; } map;
		struct { uint64_t device_va; uint64_t size; } import;
	};
};

union mdw_mem_args {
	struct mdw_mem_in in;
	struct mdw_mem_out out;
};
#define APU_MDW_IOCTL_MEM _IOWR(APUSYS_MAGICNO, 33, union mdw_mem_args)

/* ---------------- CMD ('A', 34) ---------------- */
enum mdw_cmd_ioctl_op {
	MDW_CMD_IOCTL_RUN       = 0,
	MDW_CMD_IOCTL_RUN_STALE = 1, /* re-run kept cmd; cmdbufs are NOT re-copied in */
	MDW_CMD_IOCTL_DEL       = 2,
	MDW_CMD_IOCTL_ENQ       = 3,
};

enum {
	MDW_CB_BIDIRECTIONAL = 0, /* copy in before, copy out after */
	MDW_CB_IN            = 1, /* copy in only */
	MDW_CB_OUT           = 2, /* copy out only */
};

struct mdw_subcmd_exec_info {
	uint32_t driver_time;
	uint32_t ip_time;
	uint32_t ip_start_ts;
	uint32_t ip_end_ts;
	uint32_t bw;
	uint32_t boost;
	uint32_t tcm_usage;
	int32_t  ret;
	uint32_t was_preempted;
	uint32_t executed_core_bitmap;
	uint32_t vsid;
};

struct mdw_cmd_exec_info {
	uint64_t sc_rets;      /* bit i set = subcmd i failed */
	int64_t  ret;
	uint64_t total_us;
	uint64_t inference_id;
};
/* exec_infos buffer = struct mdw_cmd_exec_info + num_subcmds * struct mdw_subcmd_exec_info */

struct mdw_subcmd_cmdbuf {
	uint64_t handle;    /* fd of a MEM_ALLOC'd buffer of THIS session */
	uint32_t size;      /* must equal the allocated size exactly */
	uint32_t align;     /* 0 -> 128 */
	uint32_t direction; /* MDW_CB_* */
};

struct mdw_subcmd_info {
	uint32_t type;          /* APUSYS_DEVICE_* */
	uint32_t suggest_time;
	uint32_t vlm_usage;
	uint32_t vlm_ctx_id;    /* < 64 (no kernel bound check on ap plat!) */
	uint32_t vlm_force;
	uint32_t boost;         /* 0..100 */
	uint32_t turbo_boost;
	uint32_t min_boost;
	uint32_t max_boost;
	uint32_t hse_en;
	uint32_t pack_id;       /* < 64 (no kernel bound check on ap plat!) */
	uint32_t driver_time;
	uint32_t ip_time;
	uint32_t bw;
	uint32_t affinity;
	uint32_t trigger_type;
	uint32_t num_cmdbufs;
	uint64_t cmdbufs;       /* user ptr to struct mdw_subcmd_cmdbuf[num_cmdbufs] */
	/* ---- fields below are absent from the midware 2.0 (80 B) layout ---- */
	uint32_t predecessors_start_idx;
	uint32_t predecessors_num;
	uint32_t pack_friends_start_idx;
	uint32_t pack_friends_num;
};

struct mdw_subcmd_link_v1 {
	uint32_t producer_idx;
	uint32_t consumer_idx;
	uint32_t vid;
	uint64_t va;
	uint64_t x;
	uint64_t y;
};

struct mdw_cmd_in {
	uint32_t op;
	uint64_t reserved;
	int64_t  id;
	union {
		struct {
			uint64_t uid;
			uint32_t priority;
			uint32_t hardlimit;
			uint32_t softlimit;   /* !=0 and *_RT device exists -> runs on RT device */
			uint32_t fastmem_ms;
			uint32_t power_save;
			uint32_t power_plcy;
			uint32_t power_dtime;
			uint32_t power_etime;
			uint32_t app_type;
			uint32_t flags;
			uint32_t num_subcmds;  /* keep <= 63 (sc_bitmask is 1ULL<<n) */
			uint64_t subcmd_infos; /* user ptr */
			uint64_t adj_matrix;   /* user ptr to n*n bytes; MUST be non-NULL on ap plat */
			uint64_t fence;        /* in: sync_file fd to wait on (or -1/0 none) */
			uint64_t exec_infos;   /* fd of MEM_ALLOC'd buffer */
			uint32_t num_links;
			uint64_t links;
			uint32_t inference_ms;
			uint32_t tolerance_ms;
			uint64_t is_dtime_set;
			uint32_t u_pid;
			/* ---- fields below are absent from the midware 2.0 (152 B) layout ---- */
			uint32_t hse_num;
			uint64_t function_bitmask;
			uint64_t auto_dvfs_target_time;
			uint64_t prev_exec_ms;
			uint64_t prev_mem_transactions;
			uint64_t execute_orders;
			uint64_t predecessors;
			uint32_t predecessors_num;
			uint64_t pack_friends;
			uint32_t pack_friends_num;
			uint64_t end_vertices;
			uint32_t end_vertices_num;
		} exec;
	};
};

struct mdw_cmd_out {
	union {
		struct {
			uint64_t id;           /* idr id (1..63); 0 never valid */
			uint64_t fence;        /* sync_file fd, signalled on completion */
			uint64_t cmd_done_usr;
			uint64_t ext_id;
			uint64_t reserved;
		} exec;
	};
};

union mdw_cmd_args {
	struct mdw_cmd_in in;
	struct mdw_cmd_out out;
};
#define APU_MDW_IOCTL_CMD _IOWR(APUSYS_MAGICNO, 34, union mdw_cmd_args)

/* midware 2.0 compat (kdm 5c7c3142): 152 B command, 80 B subcmd infos; on a
 * version-2 device a RUN through this size is auto-deleted (kdm 1b4daeaf). */
#define MDW_CMD_ARGS_V2_SIZE    152
#define MDW_SUBCMD_INFO_V2_SIZE 80
#define APU_MDW_IOCTL_CMD_V2 _IOC(_IOC_READ | _IOC_WRITE, APUSYS_MAGICNO, 34, MDW_CMD_ARGS_V2_SIZE)

/* ---------------- UTIL ('A', 35) ---------------- */
enum mdw_util_ioctl_op {
	MDW_UTIL_IOCTL_SETPOWER = 0,
	MDW_UTIL_IOCTL_UCMD     = 1,
	MDW_UTIL_IOCTL_INFO     = 2, /* POWERPOLICY: accepted, no-op */
};

struct mdw_util_in {
	uint32_t op;
	union {
		struct { uint32_t dev_type; uint32_t core_idx; uint32_t boost; uint64_t reserve; } power;
		struct { uint32_t dev_type; uint32_t size; uint64_t handle; } ucmd; /* handle = USER POINTER, size <= 1 MiB, copied in and back out */
		struct { uint32_t type; uint64_t value; uint64_t reserve; } info;
	};
};

union mdw_util_args {
	struct mdw_util_in in;
};
#define APU_MDW_IOCTL_UTIL _IOWR(APUSYS_MAGICNO, 35, union mdw_util_args)

/* device type enum omitted in core copy: values identical to APUSYS_DEVICE_E in apusys_abi.h */

/* ---------------- dma-buf (linux/dma-buf.h) ---------------- */
#ifndef DMA_BUF_BASE
struct dma_buf_sync { uint64_t flags; };
#define DMA_BUF_SYNC_READ  (1 << 0)
#define DMA_BUF_SYNC_WRITE (2 << 0)
#define DMA_BUF_SYNC_RW    (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START (0 << 2)
#define DMA_BUF_SYNC_END   (1 << 2)
#define DMA_BUF_BASE 'b'
#define DMA_BUF_IOCTL_SYNC     _IOW(DMA_BUF_BASE, 0, struct dma_buf_sync) /* 0x40086200 */
#define DMA_BUF_SET_NAME_B     _IOW(DMA_BUF_BASE, 1, uint64_t)            /* 0x40086201 */
#endif

#ifdef __cplusplus
#define APU_SA static_assert
#else
#define APU_SA _Static_assert
#endif
APU_SA(sizeof(union mdw_hs_args) == 40, "hs");
APU_SA(sizeof(union mdw_mem_args) == 48, "mem");
APU_SA(sizeof(union mdw_cmd_args) == 240, "cmd");
APU_SA(offsetof(struct mdw_cmd_in, exec.hse_num) == 0x94, "cmd v2 end");
APU_SA(sizeof(struct mdw_subcmd_info) == 96, "sc info");
APU_SA(offsetof(struct mdw_subcmd_info, predecessors_start_idx) == 80, "sc info v2 end");
APU_SA(sizeof(struct mdw_subcmd_cmdbuf) == 24, "cmdbuf");
APU_SA(sizeof(struct mdw_cmd_exec_info) == 32, "cexec");
APU_SA(sizeof(struct mdw_subcmd_exec_info) == 44, "scexec");
APU_SA(sizeof(union mdw_util_args) == 32, "util");
APU_SA(sizeof(struct mdw_subcmd_link_v1) == 40, "link");

#endif /* APU_MDW30_UAPI_H */
