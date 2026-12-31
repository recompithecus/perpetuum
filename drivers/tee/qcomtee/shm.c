// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#include "qcomtee.h"

/**
 * define MAX_OUTBOUND_BUFFER_SIZE - Maximum size of outbound buffers.
 *
 * The size of outbound buffer depends on QTEE callback requests.
 */
#define MAX_OUTBOUND_BUFFER_SIZE SZ_4K

/**
 * define MAX_INBOUND_BUFFER_SIZE - Maximum size of the inbound buffer.
 *
 * The size of the inbound buffer depends on the user's requests,
 * specifically the number of IB and OB arguments. If an invocation
 * requires a size larger than %MAX_INBOUND_BUFFER_SIZE, the user should
 * consider using another form of shared memory with QTEE.
 */
#define MAX_INBOUND_BUFFER_SIZE SZ_4M

/**
 * qcomtee_msg_buffers_alloc() - Allocate inbound and outbound buffers.
 * @oic: context to use for the current invocation.
 * @u: array of arguments for the current invocation.
 *
 * It calculates the size of inbound and outbound buffers based on the
 * arguments in @u. It allocates the buffers from the teedev pool.
 *
 * Return: On success, returns 0. On error, returns < 0.
 */
int qcomtee_msg_buffers_alloc(struct qcomtee_object_invoke_ctx *oic,
			      struct qcomtee_arg *u)
{
	struct tee_context *ctx = oic->ctx;
	struct tee_shm *shm;
	size_t size;
	int i;

	/* Start offset in a message for buffer arguments. */
	size = qcomtee_msg_buffer_args(struct qcomtee_msg_object_invoke,
				       qcomtee_args_len(u));
	if (size > MAX_INBOUND_BUFFER_SIZE)
		return -EINVAL;

	/* Add size of IB arguments. */
	qcomtee_arg_for_each_input_buffer(i, u) {
		size = size_add(size, qcomtee_msg_offset_align(u[i].b.size));
		if (size > MAX_INBOUND_BUFFER_SIZE)
			return -EINVAL;
	}

	/* Add size of OB arguments. */
	qcomtee_arg_for_each_output_buffer(i, u) {
		size = size_add(size, qcomtee_msg_offset_align(u[i].b.size));
		if (size > MAX_INBOUND_BUFFER_SIZE)
			return -EINVAL;
	}

	shm = tee_shm_alloc_priv_buf(ctx, size);
	if (IS_ERR(shm))
		return PTR_ERR(shm);

	/* Allocate inbound buffer. */
	oic->in_shm = shm;
	shm = tee_shm_alloc_priv_buf(ctx, MAX_OUTBOUND_BUFFER_SIZE);
	if (IS_ERR(shm)) {
		tee_shm_free(oic->in_shm);

		return PTR_ERR(shm);
	}
	/* Allocate outbound buffer. */
	oic->out_shm = shm;

	oic->in_msg.addr = tee_shm_get_va(oic->in_shm, 0);
	oic->in_msg.size = tee_shm_get_size(oic->in_shm);
	oic->out_msg.addr = tee_shm_get_va(oic->out_shm, 0);
	oic->out_msg.size = tee_shm_get_size(oic->out_shm);
	/* QTEE assume unused buffers are zeroed. */
	memzero_explicit(oic->in_msg.addr, oic->in_msg.size);
	memzero_explicit(oic->out_msg.addr, oic->out_msg.size);

	return 0;
}

void qcomtee_msg_buffers_free(struct qcomtee_object_invoke_ctx *oic)
{
	tee_shm_free(oic->in_shm);
	tee_shm_free(oic->out_shm);
}

/*
 * Keep ordinary QTEE messages on the proven page-backed path. Samsung's
 * QSEECom compatibility layer gives dualfp two contiguous 0x2a4000-byte
 * objects in addition to its large signed image. Back those objects with
 * Qualcomm's TZMEM allocator: unlike a DMA address returned for the qcomtee
 * platform device, qcom_tzmem_to_phys() is the physical address expected by
 * the SHM bridge and by the secure-world memory-object callback.
 *
 * The EL721 ABI uses 32-bit physical addresses, matching stock's qseecom and
 * qseecom-ta CMA pools, so every TZMEM allocation is requested from DMA32 and
 * checked before it is exposed to TrustZone.
 */
#define QCOMTEE_SHM_POOL_MAX_SIZE	SZ_32M
#define QCOMTEE_TZMEM_OBJECT_MIN_SIZE	SZ_2M
#define QCOMTEE_BRIDGED_SHM_MAX_SIZE	SZ_4M

static int qcomtee_shm_register(struct tee_context *ctx, struct tee_shm *shm,
				struct page **pages, size_t num_pages,
				unsigned long start)
{
	return qcom_tzmem_shm_bridge_create(shm->paddr, shm->size,
					    &shm->sec_world_id);
}

static int qcomtee_shm_unregister(struct tee_context *ctx, struct tee_shm *shm)
{
	return qcom_tzmem_shm_bridge_delete(shm->sec_world_id);
}

struct qcomtee_shm_pool {
	struct tee_shm_pool base;
	struct qcom_tzmem_pool *tzmem;
};

static struct qcomtee_shm_pool *to_qcomtee_shm_pool(struct tee_shm_pool *pool)
{
	return container_of(pool, struct qcomtee_shm_pool, base);
}

/*
 * Samsung's BAUTH application does not only read the two non-secure buffers it
 * is handed: for enrolment and identification it registers them with QTEE
 * itself, and that registration only succeeds when the range matches one SHM
 * bridge exactly.  A TZMEM sub-allocation lives inside a larger bridged area,
 * so give every large object its own contiguous DMA32 allocation and its own
 * bridge, the way the stock qseecom path does with a dma-buf.
 */
struct qcomtee_bridged_shm {
	struct list_head node;
	void *vaddr;
	size_t size;
	u64 handle;
};

static LIST_HEAD(qcomtee_bridged_shms);
static DEFINE_MUTEX(qcomtee_bridged_lock);

static int qcomtee_bridged_alloc(struct tee_shm *shm, size_t size)
{
	struct qcomtee_bridged_shm *bridged;
	phys_addr_t paddr;
	void *vaddr;
	int ret;

	bridged = kzalloc(sizeof(*bridged), GFP_KERNEL);
	if (!bridged)
		return -ENOMEM;

	vaddr = alloc_pages_exact(size, GFP_KERNEL | GFP_DMA32 | __GFP_ZERO);
	if (!vaddr) {
		kfree(bridged);
		return -ENOMEM;
	}

	paddr = virt_to_phys(vaddr);
	if (paddr > U32_MAX || size - 1 > U32_MAX - paddr) {
		free_pages_exact(vaddr, size);
		kfree(bridged);
		return -EOVERFLOW;
	}

	ret = qcom_tzmem_shm_bridge_create(paddr, size, &bridged->handle);
	if (ret) {
		pr_debug("bridge creation failed: %d\n", ret);
		free_pages_exact(vaddr, size);
		kfree(bridged);
		return ret;
	}

	pr_debug("bridged object: paddr %pa size %zu handle %llu\n",
		&paddr, size, bridged->handle);
	bridged->vaddr = vaddr;
	bridged->size = size;
	mutex_lock(&qcomtee_bridged_lock);
	list_add(&bridged->node, &qcomtee_bridged_shms);
	mutex_unlock(&qcomtee_bridged_lock);

	shm->kaddr = vaddr;
	shm->paddr = paddr;
	shm->size = size;
	shm->pages = NULL;
	shm->num_pages = 0;

	return 0;
}

static bool qcomtee_bridged_free(struct tee_shm *shm)
{
	struct qcomtee_bridged_shm *bridged;

	mutex_lock(&qcomtee_bridged_lock);
	list_for_each_entry(bridged, &qcomtee_bridged_shms, node) {
		if (bridged->vaddr != shm->kaddr)
			continue;
		list_del(&bridged->node);
		mutex_unlock(&qcomtee_bridged_lock);

		if (qcom_tzmem_shm_bridge_delete(bridged->handle)) {
			pr_err("keeping pages for shm paddr %pa size %zu after SHM bridge delete failure\n",
			       &shm->paddr, bridged->size);
		} else {
			memzero_explicit(bridged->vaddr, bridged->size);
			free_pages_exact(bridged->vaddr, bridged->size);
		}
		kfree(bridged);

		shm->kaddr = NULL;
		shm->paddr = 0;
		shm->size = 0;

		return true;
	}
	mutex_unlock(&qcomtee_bridged_lock);

	return false;
}

static int pool_op_alloc(struct tee_shm_pool *pool, struct tee_shm *shm,
			 size_t size, size_t align)
{
	struct qcomtee_shm_pool *qpool = to_qcomtee_shm_pool(pool);
	phys_addr_t paddr;
	void *vaddr;

	if (size < QCOMTEE_TZMEM_OBJECT_MIN_SIZE)
		return tee_dyn_shm_alloc_helper(shm, size, align,
						qcomtee_shm_register);

	size = PAGE_ALIGN(size);
	/* A page-backed object is enough to be read, but the BAUTH application
	 * registers its two buffers with QTEE itself, which needs one whole
	 * contiguous bridge.  Objects in that size range get one of their own;
	 * the signed TA image is far larger and stays on the TZMEM pool. */
	if (size <= QCOMTEE_BRIDGED_SHM_MAX_SIZE &&
	    !qcomtee_bridged_alloc(shm, size))
		return 0;

	vaddr = qcom_tzmem_alloc(qpool->tzmem, size,
				  GFP_KERNEL | GFP_DMA32);
	if (!vaddr)
		return -ENOMEM;

	paddr = qcom_tzmem_to_phys(vaddr);
	if (!paddr || paddr > U32_MAX || size - 1 > U32_MAX - paddr) {
		qcom_tzmem_free(vaddr);
		return -EOVERFLOW;
	}

	memzero_explicit(vaddr, size);
	shm->kaddr = vaddr;
	shm->paddr = paddr;
	shm->size = size;
	shm->pages = NULL;
	shm->num_pages = 0;

	return 0;
}

static void pool_op_free(struct tee_shm_pool *pool, struct tee_shm *shm)
{
	if (shm->pages) {
		/* As before this change: keep what the secure world still has. */
		if (qcomtee_shm_unregister(shm->ctx, shm)) {
			pr_err("keeping pages for shm paddr %pa size %zu after SHM bridge delete failure\n",
			       &shm->paddr, shm->size);
			kfree(shm->pages);
			shm->pages = NULL;
			shm->kaddr = NULL;
			return;
		}
		tee_dyn_shm_free_helper(shm, NULL);
		return;
	}

	if (qcomtee_bridged_free(shm))
		return;

	memzero_explicit(shm->kaddr, shm->size);
	qcom_tzmem_free(shm->kaddr);
	shm->kaddr = NULL;
	shm->paddr = 0;
	shm->size = 0;
}

static void pool_op_destroy_pool(struct tee_shm_pool *pool)
{
	struct qcomtee_shm_pool *qpool = to_qcomtee_shm_pool(pool);

	qcom_tzmem_pool_free(qpool->tzmem);
	kfree(qpool);
}

static const struct tee_shm_pool_ops pool_ops = {
	.alloc = pool_op_alloc,
	.free = pool_op_free,
	.destroy_pool = pool_op_destroy_pool,
};

struct tee_shm_pool *qcomtee_shm_pool_alloc(void)
{
	const struct qcom_tzmem_pool_config config = {
		.policy = QCOM_TZMEM_POLICY_ON_DEMAND,
		.max_size = QCOMTEE_SHM_POOL_MAX_SIZE,
	};
	struct qcomtee_shm_pool *pool;

	pool = kzalloc_obj(*pool);
	if (!pool)
		return ERR_PTR(-ENOMEM);

	pool->tzmem = qcom_tzmem_pool_new(&config);
	if (IS_ERR(pool->tzmem)) {
		struct qcom_tzmem_pool *tzmem = pool->tzmem;

		kfree(pool);
		return ERR_CAST(tzmem);
	}

	pool->base.ops = &pool_ops;

	return &pool->base;
}
