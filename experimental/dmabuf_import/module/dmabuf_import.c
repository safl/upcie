// SPDX-License-Identifier: GPL-2.0
/*
 * dmabuf_import - standalone (out-of-tree) dma-buf importer
 *
 * Imports an external dma-buf and shares its DMA addresses with userspace.
 * Any dma-buf will do, whoever exported it: a memfd wrapped by udmabuf, or
 * device memory from a GPU driver. Only exported dma-buf core APIs are used,
 * so it builds out-of-tree against a stock kernel.
 */
#include <linux/module.h>
#include <linux/version.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/rbtree.h>
#include <linux/sched.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/pci.h>

#include "dmabuf_import.h"

/* Forward decl: the ioctl handlers need the device for dma_buf_attach. */
static struct miscdevice dmabuf_import_misc;

/**
 * The device an import is made for, and the pci_dev reference to drop after
 *
 * A NULL or empty `bdf` means this module's own misc device: it has no PCI
 * parent, so an exporter asked about peer-to-peer has no bus path to weigh and
 * may migrate the buffer to system memory instead of handing out its own.
 *
 * @return The device to attach as; never NULL
 */
static struct device *dmabuf_import_dev(const char *bdf, struct pci_dev **pdev_out)
{
	unsigned int dom, bus, slot, func;
	struct pci_dev *pdev;
	int consumed = 0;

	*pdev_out = NULL;

	if (!bdf || !bdf[0])
		return dmabuf_import_misc.this_device;

	/* Bounded and fully consumed: PCI_DEVFN() silently folds an out-of-range
	 * function into another device's devfn, so "0000:01:00.8" would attach
	 * to 01:01.0 rather than fail. */
	if (sscanf(bdf, "%x:%x:%x.%x%n", &dom, &bus, &slot, &func, &consumed) != 4)
		return ERR_PTR(-EINVAL);
	if ((consumed != (int)strlen(bdf)) || (dom > 0xffff) || (bus > 0xff) || (slot > 31) ||
	    (func > 7))
		return ERR_PTR(-EINVAL);

	pdev = pci_get_domain_bus_and_slot(dom, bus, PCI_DEVFN(slot, func));
	if (!pdev)
		return ERR_PTR(-ENODEV);

	*pdev_out = pdev;

	return &pdev->dev;
}

/* ---- imported dma-buf tracking ----------------------------------------- */

/*
 * The shared table, which DMABUF_IMPORT_ATTACH still uses. Keyed by a dma-buf
 * descriptor number, which means something only inside the process that holds
 * it, and holding what it is given until a DETACH arrives.
 */
static struct rb_root dmabuf_import_tree = RB_ROOT;
static DEFINE_MUTEX(dmabuf_import_treelock);

/*
 * What one open of the device owns, for DMABUF_IMPORT_ATTACH_BDF
 *
 * An import is a kernel reference to a buffer somebody else allocated, so it
 * needs an owner the kernel reclaims on its own: a process that is killed
 * sends no ioctl. A file descriptor is that, and every process has one of its
 * own, which is also what keeps two of them from naming each other's imports.
 */
struct dmabuf_import_file {
	struct rb_root	tree;
	struct mutex	lock;
};

/* Where a lookup found a desc, so DETACH removes it from the right place. */
struct dmabuf_import_where {
	struct rb_root	*tree;
	struct mutex	*lock;
};

static void dmabuf_import_where(struct file *filp, bool owned,
				struct dmabuf_import_where *out)
{
	struct dmabuf_import_file *owner = filp->private_data;

	if (owned) {
		out->tree = &owner->tree;
		out->lock = &owner->lock;
	} else {
		out->tree = &dmabuf_import_tree;
		out->lock = &dmabuf_import_treelock;
	}
}

struct dmabuf_import_desc {
	int				dma_buf_fd;
	enum dma_data_direction		dir;
	struct dma_buf_attachment	*attach;
	struct dma_buf			*dma_buf;
	struct sg_table			*sgt;
	bool				pinned;
	bool				dying;
	struct pci_dev			*pdev; ///< Held while attached as that device
	char				importer[DMABUF_IMPORT_BDF_LEN];
	struct rb_node			node;
};

/*
 * The addresses handed to userspace are programmed into a device, so the
 * buffer must stay where it is; the attachment is pinned for its whole life.
 * move_notify exists because a dynamic attachment requires one, and a dynamic
 * attachment is what carries allow_peer2peer.
 *
 * Exporters also call this while an attachment is being set up, since pinning
 * may itself migrate the buffer, and again while it is torn down. Neither is a
 * move anybody needs to hear about, so only an import whose addresses have
 * been handed out is reported.
 */
static void dmabuf_import_move_notify(struct dma_buf_attachment *attach)
{
	struct dmabuf_import_desc *desc = attach->importer_priv;

	if (!desc || !desc->sgt || desc->dying)
		return;

	dev_warn_once(attach->dev, "exporter moved a pinned import; addresses are stale\n");
}

/*
 * allow_peer2peer tells an exporter that this importer can address device
 * memory over PCIe rather than only system memory. Without it a GPU exporter
 * refuses to map its VRAM and the attach fails with -EOPNOTSUPP, which is
 * exactly what device memory is wanted for here.
 */
static const struct dma_buf_attach_ops dmabuf_import_attach_ops = {
	.allow_peer2peer	= true,
	/* Linux 7.1 renamed the callback; it is called as before */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
	.invalidate_mappings	= dmabuf_import_move_notify,
#else
	.move_notify		= dmabuf_import_move_notify,
#endif
};

static struct dmabuf_import_desc *dmabuf_import_tree_find(struct rb_root *root, int dma_buf_fd)
{
	struct dmabuf_import_desc *this;
	struct rb_node *node = root->rb_node;

	while (node) {
		this = container_of(node, struct dmabuf_import_desc, node);

		if (dma_buf_fd < this->dma_buf_fd)
			node = node->rb_left;
		else if (dma_buf_fd > this->dma_buf_fd)
			node = node->rb_right;
		else
			return this;
	}
	return NULL;
}

static int dmabuf_import_tree_insert(struct rb_root *root, struct dmabuf_import_desc *desc)
{
	struct dmabuf_import_desc *this;
	struct rb_node **link = &root->rb_node;
	struct rb_node *parent = NULL;

	while (*link) {
		this = container_of(*link, struct dmabuf_import_desc, node);
		parent = *link;

		if (desc->dma_buf_fd < this->dma_buf_fd)
			link = &parent->rb_left;
		else if (desc->dma_buf_fd > this->dma_buf_fd)
			link = &parent->rb_right;
		else
			return -EEXIST;
	}

	rb_link_node(&desc->node, parent, link);
	rb_insert_color(&desc->node, root);

	return 0;
}

/*
 * Whether `fd` still names the buffer `desc` was made for.
 *
 * A descriptor closed without a DETACH leaves its import behind, which is
 * allowed: the import holds its own reference and the addresses stay good, so
 * a closed descriptor is not an error here. The number is then free to be
 * given to another buffer, and answering for that one with this import would
 * hand out the wrong addresses.
 *
 * Nothing is torn down on a mismatch. An import whose descriptor is gone may
 * still have its addresses in a device, and the module cannot tell that from
 * one nobody wants, so the caller is told to sort it out with an explicit
 * DETACH.
 */
static int dmabuf_import_desc_verify(struct dmabuf_import_desc *desc, int dma_buf_fd,
				     bool require_live)
{
	struct dma_buf *now = dma_buf_get(dma_buf_fd);
	int ret = 0;

	if (IS_ERR(now)) {
		/* The number names no dma-buf: either nothing at all, or a
		 * file of some other kind that ordinary descriptor reuse put
		 * there. Neither can be a buffer some import answers for, so
		 * for a lookup the import is still the one that was meant.
		 * An attach wants a buffer to attach and has none. */
		return require_live ? -ESTALE : 0;
	}

	if (now != desc->dma_buf)
		ret = -ESTALE;

	dma_buf_put(now);

	return ret;
}

/*
 * An import made either way, the caller's own first. A descriptor number can
 * name one import in this file and a different one in the shared table, and
 * the caller's own is the one it meant.
 *
 * `verify` rejects an import whose descriptor number has since been given to
 * another buffer. DETACH passes false: it has to work on an import whose
 * descriptor is gone, which is the whole reason it exists.
 *
 * Returns with `where->lock` held, which the caller drops once it has finished
 * with the desc: what a desc points at is torn down by DETACH under that same
 * lock, so reading it after dropping the lock is reading freed memory.
 */
static struct dmabuf_import_desc *dmabuf_import_desc_get(struct file *filp, int dma_buf_fd,
							 struct dmabuf_import_where *where,
							 bool verify)
{
	struct dmabuf_import_file *owner = filp->private_data;
	struct dmabuf_import_desc *desc;

	if (mutex_lock_killable(&owner->lock)) {
		where->tree = NULL;
		where->lock = NULL;
		return ERR_PTR(-EINTR);
	}
	desc = dmabuf_import_tree_find(&owner->tree, dma_buf_fd);
	if (desc) {
		int ret = verify ? dmabuf_import_desc_verify(desc, dma_buf_fd, false) : 0;

		if (ret) {
			mutex_unlock(&owner->lock);
			where->tree = NULL;
			where->lock = NULL;
			return ERR_PTR(ret);
		}

		where->tree = &owner->tree;
		where->lock = &owner->lock;
		return desc;
	}
	mutex_unlock(&owner->lock);

	if (mutex_lock_killable(&dmabuf_import_treelock)) {
		where->tree = NULL;
		where->lock = NULL;
		return ERR_PTR(-EINTR);
	}
	desc = dmabuf_import_tree_find(&dmabuf_import_tree, dma_buf_fd);
	if (desc) {
		int ret = verify ? dmabuf_import_desc_verify(desc, dma_buf_fd, false) : 0;

		if (ret) {
			mutex_unlock(&dmabuf_import_treelock);
			where->tree = NULL;
			where->lock = NULL;
			return ERR_PTR(ret);
		}

		where->tree = &dmabuf_import_tree;
		where->lock = &dmabuf_import_treelock;
		return desc;
	}
	mutex_unlock(&dmabuf_import_treelock);

	where->tree = NULL;
	where->lock = NULL;

	return ERR_PTR(-EINVAL);
}

/*
 * Tear down a desc's dma-buf attachment and free it. The desc must already be
 * out of, or never have been in, a tree.
 *
 * The dma-buf teardown sleeps and takes dma_resv_lock, which is why the trees
 * are guarded by mutexes rather than rwlocks. DETACH calls this while still
 * holding the lock the desc was found under, so no reader holding that lock
 * can be left looking at freed memory. The attach error path and
 * dmabuf_import_release() call it without a lock, on a desc nothing else can
 * reach.
 */
static void dmabuf_import_desc_destroy(struct dmabuf_import_desc *desc)
{
	if (!desc)
		return;

	desc->dying = true;

	if (desc->sgt || desc->pinned) {
		dma_resv_lock(desc->dma_buf->resv, NULL);
		if (desc->sgt)
			dma_buf_unmap_attachment(desc->attach, desc->sgt, desc->dir);
		if (desc->pinned)
			dma_buf_unpin(desc->attach);
		dma_resv_unlock(desc->dma_buf->resv);
	}
	if (desc->attach)
		dma_buf_detach(desc->dma_buf, desc->attach);
	if (desc->pdev)
		pci_dev_put(desc->pdev);
	if (desc->dma_buf)
		dma_buf_put(desc->dma_buf);

	kfree(desc);
}

/*
 * Returns holding `where->lock` on success, as dmabuf_import_desc_get() does
 * and for the same reason: what `*desc` points at is torn down by DETACH under
 * that lock, so the caller reads it before dropping the lock, not after.
 */
static int dmabuf_import_attach_locked(struct file *filp, bool owned,
			  struct dmabuf_import_desc **desc, int dma_buf_fd,
			  const char *bdf, enum dma_data_direction dir,
			  struct dmabuf_import_where *where_out)
{
	struct dmabuf_import_where where;
	struct dmabuf_import_desc *tmp;
	struct device *dev;
	int ret;

	dmabuf_import_where(filp, owned, &where);
	*where_out = where;

	/* Held across the build below as well as the lookup: an attach that
	 * found nothing must be the one that inserts, and the teardown it may
	 * have to do sleeps, which is why this is a mutex. Killable, because an
	 * attach ahead of us can sit in the exporter for as long as it likes. */
	if (mutex_lock_killable(where.lock))
		return -EINTR;

	tmp = dmabuf_import_tree_find(where.tree, dma_buf_fd);
	if (tmp) {
		struct pci_dev *pdev = NULL;
		struct device *dev_want;
		int mismatch;

		/* Both tables, the shared one included: the shared table is
		 * where two processes' numbers meet, and answering the second
		 * with the first's import is how the old form handed out the
		 * wrong buffer's addresses. Refusing is a change to that form,
		 * and a deliberate one: an error can be handled, wrong DMA
		 * addresses cannot. */
		ret = dmabuf_import_desc_verify(tmp, dma_buf_fd, true);
		if (ret) {
			mutex_unlock(where.lock);
			pr_warn_ratelimited(
				"dmabuf_import: descriptor %d no longer names the buffer it "
				"was imported for; detach it first\n",
				dma_buf_fd);
			return ret;
		}

		/* Compared as the device rather than as the string that names
		 * it: dmabuf_import_dev() takes spellings that pci_name() does
		 * not produce, and the same device written two ways is still
		 * the same device. */
		dev_want = dmabuf_import_dev(bdf, &pdev);
		if (IS_ERR(dev_want)) {
			mutex_unlock(where.lock);
			return PTR_ERR(dev_want);
		}

		/* Attaching again is fine, but only as the same device: the
		 * importer decides what the exporter hands back, so returning
		 * the existing attachment for a different one would answer a
		 * question nobody asked. */
		mismatch = strcmp(tmp->importer, pdev ? pci_name(pdev) : "misc");
		if (pdev)
			pci_dev_put(pdev);

		if (mismatch) {
			/* Not through err: that one is already in the tree and
			 * is somebody's, so it must not be torn down here. */
			mutex_unlock(where.lock);
			pr_warn_ratelimited(
				"dmabuf_import: attached as %s, cannot re-attach as %s\n",
				tmp->importer, bdf && bdf[0] ? bdf : "misc");
			return -EBUSY;
		}

		*desc = tmp;
		return 0;
	}

	tmp = kzalloc(sizeof(*tmp), GFP_KERNEL);
	if (!tmp) {
		mutex_unlock(where.lock);
		return -ENOMEM;
	}

	tmp->dir = dir;
	tmp->dma_buf = dma_buf_get(dma_buf_fd);
	if (IS_ERR(tmp->dma_buf)) {
		ret = PTR_ERR(tmp->dma_buf);
		tmp->dma_buf = NULL;
		goto err;
	}

	dev = dmabuf_import_dev(bdf, &tmp->pdev);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err;
	}

	snprintf(tmp->importer, sizeof(tmp->importer), "%s",
		 tmp->pdev ? pci_name(tmp->pdev) : "misc");

	tmp->attach = dma_buf_dynamic_attach(tmp->dma_buf, dev, &dmabuf_import_attach_ops, tmp);
	if (IS_ERR(tmp->attach)) {
		ret = PTR_ERR(tmp->attach);
		tmp->attach = NULL;
		goto err;
	}

	/* Pinned before mapping and held pinned: the caller programs these
	 * addresses into a device and cannot be told to re-read them. */
	dma_resv_lock(tmp->dma_buf->resv, NULL);
	ret = dma_buf_pin(tmp->attach);
	if (!ret) {
		tmp->pinned = true;

		tmp->sgt = dma_buf_map_attachment(tmp->attach, dir);
		if (IS_ERR(tmp->sgt)) {
			ret = PTR_ERR(tmp->sgt);
			tmp->sgt = NULL;
		}
	}
	/* Pinning may have moved the buffer: the addresses are good once that is done */
	if (!ret) {
		long w = dma_resv_wait_timeout(tmp->dma_buf->resv, DMA_RESV_USAGE_KERNEL, false,
					       MAX_SCHEDULE_TIMEOUT);
		if (w < 0)
			ret = (int)w;
	}
	dma_resv_unlock(tmp->dma_buf->resv);
	if (ret)
		goto err;

	tmp->dir = dir;
	tmp->dma_buf_fd = dma_buf_fd;

	ret = dmabuf_import_tree_insert(where.tree, tmp);
	if (ret)
		goto err;

	*desc = tmp;
	return 0;
err:
	/* Every goto here comes from the build path, which holds the lock and
	 * owns tmp; the earlier returns unlock for themselves and own nothing
	 * to tear down. */
	mutex_unlock(where.lock);
	dmabuf_import_desc_destroy(tmp);
	return ret;
}

/* ---- ioctls ------------------------------------------------------------- */

static long dmabuf_import_ioctl_attach(struct file *filp, unsigned long arg)
{
	struct dmabuf_import_attach __user *uattach;
	struct dmabuf_import_attach attach;
	struct dmabuf_import_desc *desc;
	struct dmabuf_import_where where;
	int ret;

	uattach = (void __user *)arg;

	if (copy_from_user(&attach, uattach, sizeof(attach)))
		return -EFAULT;

	/* Ratelimited rather than once, so a caller that starts using this
	 * later is still named. The limit is per callsite rather than per
	 * process, so one chatty caller can suppress the line that would have
	 * named another. */
	pr_warn_ratelimited(
		"dmabuf_import: %s[%d] used DMABUF_IMPORT_ATTACH; its imports are keyed by "
		"descriptor number and are not given back when the process exits. Use "
		"DMABUF_IMPORT_ATTACH_BDF, with an empty bdf for the misc device\n",
		current->comm, task_tgid_nr(current));

	ret = dmabuf_import_attach_locked(filp, false, &desc, attach.fd, NULL,
					  DMA_BIDIRECTIONAL, &where);
	if (ret)
		return ret;

	attach.count = desc->sgt->nents;

	mutex_unlock(where.lock);

	if (copy_to_user(uattach, &attach, sizeof(attach)))
		return -EFAULT;

	return 0;
}

static long dmabuf_import_ioctl_attach_bdf(struct file *filp, unsigned long arg)
{
	struct dmabuf_import_attach_bdf __user *uattach;
	struct dmabuf_import_attach_bdf attach;
	struct dmabuf_import_desc *desc;
	struct dmabuf_import_where where;
	int ret;

	uattach = (void __user *)arg;

	if (copy_from_user(&attach, uattach, sizeof(attach)))
		return -EFAULT;

	attach.bdf[sizeof(attach.bdf) - 1] = '\0';

	ret = dmabuf_import_attach_locked(filp, true, &desc, attach.fd, attach.bdf,
					  DMA_BIDIRECTIONAL, &where);
	if (ret)
		return ret;

	attach.count = desc->sgt->nents;

	mutex_unlock(where.lock);

	if (copy_to_user(uattach, &attach, sizeof(attach)))
		return -EFAULT;

	return 0;
}

static long dmabuf_import_ioctl_detach(struct file *filp, unsigned long arg)
{
	struct dmabuf_import_where where;
	struct dmabuf_import_desc *desc;
	int fd;

	if (copy_from_user(&fd, (void __user *)arg, sizeof(fd)))
		return -EFAULT;

	/* Either kind, the caller's own first. The teardown runs under the lock
	 * the desc was found with, so a reader that has it cannot be left
	 * pointing at freed memory; it sleeps, which is why these are mutexes. */
	desc = dmabuf_import_desc_get(filp, fd, &where, false);
	if (IS_ERR(desc))
		return PTR_ERR(desc);

	rb_erase(&desc->node, where.tree);
	dmabuf_import_desc_destroy(desc);

	mutex_unlock(where.lock);

	return 0;
}

static long dmabuf_import_ioctl_get_map(struct file *filp, unsigned long arg)
{
	struct dmabuf_import_desc *desc;
	struct dmabuf_import_get_map __user *uget_map;
	struct dmabuf_import_where where;
	struct dmabuf_import_get_map get_map;
	struct dmabuf_import_dma_map *maps;
	struct scatterlist *sg;
	unsigned int count;
	long ret = 0;
	int i;

	uget_map = (void __user *)arg;

	if (copy_from_user(&get_map, uget_map, sizeof(get_map)))
		return -EFAULT;

	desc = dmabuf_import_desc_get(filp, get_map.fd, &where, true);
	if (IS_ERR(desc))
		return PTR_ERR(desc);

	/* Gathered into a kernel array under the lock and copied out after
	 * dropping it: a fault on the destination can sleep for as long as
	 * userspace makes it, and must not hold up every other ioctl on this
	 * tree while it does. Sized by what the mapping has, capped by what
	 * userspace allocated (entries 0..count-1), so a bogus count cannot
	 * inflate the allocation and index `count` is never written. */
	count = min_t(unsigned int, desc->sgt->nents, get_map.count);
	if (!count) {
		mutex_unlock(where.lock);
		return 0;
	}

	maps = kvmalloc_array(count, sizeof(*maps), GFP_KERNEL);
	if (!maps) {
		mutex_unlock(where.lock);
		return -ENOMEM;
	}

	for_each_sgtable_dma_sg(desc->sgt, sg, i) {
		if ((unsigned int)i >= count)
			break;

		maps[i].dma_addr = sg_dma_address(sg);
		maps[i].dma_len = sg_dma_len(sg);
	}

	mutex_unlock(where.lock);

	if (copy_to_user(uget_map->dma_arr, maps, array_size(count, sizeof(*maps))))
		ret = -EFAULT;

	kvfree(maps);

	return ret;
}

/*
 * Report how the mapping was made: how many segments the kernel's P2PDMA
 * framework handled, which it marks with a bus address. That is not the same
 * question as where the memory is, and does not answer it; see
 * dmabuf_import_ioctl_describe().
 */
static long dmabuf_import_ioctl_get_info(struct file *filp, unsigned long arg)
{
	struct dmabuf_import_info __user *uinfo = (void __user *)arg;
	struct dmabuf_import_info info;
	struct dmabuf_import_desc *desc;
	struct dmabuf_import_where where;
	struct scatterlist *sg;
	int i;

	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;

	/* Rejected rather than ignored, so the field stays usable for a later
	 * extension: a caller that set it meant something by it. */
	if (info.pad)
		return -EINVAL;

	desc = dmabuf_import_desc_get(filp, info.fd, &where, true);
	if (IS_ERR(desc))
		return PTR_ERR(desc);

	info.count = 0;
	info.nbus = 0;
	info.pad = 0;

	for_each_sgtable_dma_sg(desc->sgt, sg, i) {
		info.count++;
		if (sg_dma_is_bus_address(sg))
			info.nbus++;
	}

	mutex_unlock(where.lock);

	if (copy_to_user(uinfo, &info, sizeof(info)))
		return -EFAULT;

	return 0;
}

/*
 * Describe what the import turned into. Each field is a different way of asking
 * where the memory is, because none of them answers on its own: the bus-address
 * flag is set only where the kernel's P2PDMA framework did the mapping, and
 * segments with no struct page behind them are never host memory. Which device
 * the attachment was made as belongs here too, since the exporter's answer
 * depends on it.
 */
static long dmabuf_import_ioctl_describe(struct file *filp, unsigned long arg)
{
	struct dmabuf_import_describe __user *udesc = (void __user *)arg;
	struct dmabuf_import_describe out;
	struct dmabuf_import_desc *desc;
	struct dmabuf_import_where where;
	struct scatterlist *sg;
	int i;

	if (copy_from_user(&out, udesc, sizeof(out)))
		return -EFAULT;

	desc = dmabuf_import_desc_get(filp, out.fd, &where, true);
	if (IS_ERR(desc))
		return PTR_ERR(desc);

	memset(&out.exporter, 0, sizeof(out.exporter));
	out.count = 0;
	out.nbus = 0;
	out.nopage = 0;
	out.npages = 0;
	out.nbytes = 0;
	out.pinned = desc->pinned;
	for_each_sgtable_dma_sg(desc->sgt, sg, i) {
		out.count++;
		out.nbytes += sg_dma_len(sg);
		if (sg_dma_is_bus_address(sg))
			out.nbus++;
	}

	/* Pages come off the CPU-side list: mapping may coalesce, and then a DMA
	 * entry does not correspond to one entry here. */
	for_each_sgtable_sg(desc->sgt, sg, i) {
		out.npages++;
		if (!sg_page(sg))
			out.nopage++;
	}

	if (desc->dma_buf->exp_name)
		strscpy(out.exporter, desc->dma_buf->exp_name, sizeof(out.exporter));
	strscpy(out.importer, desc->importer, sizeof(out.importer));

	mutex_unlock(where.lock);

	if (copy_to_user(udesc, &out, sizeof(out)))
		return -EFAULT;

	return 0;
}

static long dmabuf_import_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case DMABUF_IMPORT_ATTACH:
		return dmabuf_import_ioctl_attach(filp, arg);
	case DMABUF_IMPORT_DETACH:
		return dmabuf_import_ioctl_detach(filp, arg);
	case DMABUF_IMPORT_GET_MAP:
		return dmabuf_import_ioctl_get_map(filp, arg);
	case DMABUF_IMPORT_GET_INFO:
		return dmabuf_import_ioctl_get_info(filp, arg);
	case DMABUF_IMPORT_ATTACH_BDF:
		return dmabuf_import_ioctl_attach_bdf(filp, arg);
	case DMABUF_IMPORT_DESCRIBE:
		return dmabuf_import_ioctl_describe(filp, arg);
	default:
		return -ENOTTY;
	}
}

/*
 * What DMABUF_IMPORT_ATTACH_BDF made on this file goes back here. The kernel
 * closes a process's descriptors however it exits, so this is what gives the
 * exporter its memory back when nobody sent a DETACH.
 */
static int dmabuf_import_open(struct inode *inode, struct file *filp)
{
	struct dmabuf_import_file *owner;

	owner = kzalloc(sizeof(*owner), GFP_KERNEL);
	if (!owner)
		return -ENOMEM;

	owner->tree = RB_ROOT;
	mutex_init(&owner->lock);
	filp->private_data = owner;

	return 0;
}

static int dmabuf_import_release(struct inode *inode, struct file *filp)
{
	struct dmabuf_import_file *owner = filp->private_data;
	struct dmabuf_import_desc *desc;
	struct rb_node *node;

	/* Nothing else can reach this file now, so the tree is walked without
	 * taking its lock. */
	while ((node = rb_first(&owner->tree))) {
		desc = container_of(node, struct dmabuf_import_desc, node);
		rb_erase(node, &owner->tree);
		dmabuf_import_desc_destroy(desc);
	}

	kfree(owner);

	return 0;
}

static const struct file_operations dmabuf_import_fops = {
	.owner		= THIS_MODULE,
	.open		= dmabuf_import_open,
	.release	= dmabuf_import_release,
	.unlocked_ioctl	= dmabuf_import_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.llseek		= noop_llseek,
};

static struct miscdevice dmabuf_import_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "dmabuf_import",
	.fops	= &dmabuf_import_fops,
	/* Root-only: it hands out DMA addresses; do not rely on the default. */
	.mode	= 0600,
};

static int __init dmabuf_import_init(void)
{
	int ret;

	ret = misc_register(&dmabuf_import_misc);
	if (ret)
		return ret;

	/* dma_buf_map_attachment needs a DMA mask; a misc device has none, and
	 * without one every attach would fail, so neither does the load. */
	ret = dma_coerce_mask_and_coherent(dmabuf_import_misc.this_device, DMA_BIT_MASK(64));
	if (ret) {
		misc_deregister(&dmabuf_import_misc);
		return ret;
	}

	return 0;
}

static void __exit dmabuf_import_exit(void)
{
	struct dmabuf_import_desc *desc;
	struct rb_node *node;

	/* Imports made with the legacy DMABUF_IMPORT_ATTACH outlive the file
	 * they were made on, so this tree can still hold some. Their
	 * attachments carry importer_ops pointing into this module's text, and
	 * nothing holds a reference on the module, so leaving them is a
	 * use-after-free the next time an exporter moves a buffer.
	 *
	 * Drained before misc_deregister(), which frees this_device: these
	 * imports were attached as that device, and tearing one down hands
	 * attach->dev back to the exporter to unmap with. Nothing can insert
	 * while this runs: exit only runs once the refcount is zero, so no
	 * file is open, and opening anew fails in fops_get() against a going
	 * module. */
	while ((node = rb_first(&dmabuf_import_tree))) {
		desc = container_of(node, struct dmabuf_import_desc, node);
		rb_erase(node, &dmabuf_import_tree);
		dmabuf_import_desc_destroy(desc);
	}

	misc_deregister(&dmabuf_import_misc);
}

module_init(dmabuf_import_init);
module_exit(dmabuf_import_exit);

/* dma_buf_map_attachment_unlocked() & friends are exported in the DMA_BUF
 * symbol namespace. The MODULE_IMPORT_NS spelling changed to a string
 * literal in v6.13. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
MODULE_IMPORT_NS("DMA_BUF");
#else
MODULE_IMPORT_NS(DMA_BUF);
#endif

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Karl Bonde Torp <k.torp@samsung.com>");
MODULE_DESCRIPTION("Out-of-tree dma-buf importer");
MODULE_VERSION("0.13.1");
