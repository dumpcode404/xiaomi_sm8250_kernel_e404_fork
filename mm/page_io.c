// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/mm/page_io.c
 *
 *  Copyright (C) 1991, 1992, 1993, 1994  Linus Torvalds
 *
 *  Swap reorganised 29.12.95, 
 *  Asynchronous swapping added 30.12.95. Stephen Tweedie
 *  Removed race in async swapping. 14.4.1996. Bruno Haible
 *  Add swap of shared pages through the page cache. 20.2.1998. Stephen Tweedie
 *  Always use brw_page, life becomes simpler. 12 May 1998 Eric Biederman
 */

#include <linux/mm.h>
#include <linux/init.h>
#include <linux/kernel_stat.h>
#include <linux/kthread.h>
#include <linux/memory_hotplug.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/gfp.h>
#include <linux/pagemap.h>
#include <linux/swap.h>
#include <linux/bio.h>
#include <linux/swapops.h>
#include <linux/buffer_head.h>
#include <linux/writeback.h>
#include <linux/frontswap.h>
#include <linux/blkdev.h>
#include <linux/psi.h>
#include <linux/uio.h>
#include <linux/sched/task.h>
#include <linux/freezer.h>
#include <asm/pgtable.h>

static struct bio *get_swap_bio(gfp_t gfp_flags,
				struct page *page, bio_end_io_t end_io)
{
	int i, nr = hpage_nr_pages(page);
	struct bio *bio;

	bio = bio_alloc(gfp_flags, nr);
	if (bio) {
		struct block_device *bdev;

		bio->bi_iter.bi_sector = map_swap_page(page, &bdev);
		bio_set_dev(bio, bdev);
		bio->bi_end_io = end_io;

		for (i = 0; i < nr; i++)
			bio_add_page(bio, page + i, PAGE_SIZE, 0);
		VM_BUG_ON(bio->bi_iter.bi_size != PAGE_SIZE * nr);
	}
	return bio;
}

void end_swap_bio_write(struct bio *bio)
{
	struct page *page = bio_first_page_all(bio);

	if (bio->bi_status) {
		SetPageError(page);
		/*
		 * We failed to write the page out to swap-space.
		 * Re-dirty the page in order to avoid it being reclaimed.
		 * Also print a dire warning that things will go BAD (tm)
		 * very quickly.
		 *
		 * Also clear PG_reclaim to avoid rotate_reclaimable_page()
		 */
		set_page_dirty(page);
		pr_alert_ratelimited("Write-error on swap-device (%u:%u:%llu)\n",
			 MAJOR(bio_dev(bio)),
			 MINOR(bio_dev(bio)),
			 (unsigned long long)bio->bi_iter.bi_sector);
		ClearPageReclaim(page);
	}
	end_page_writeback(page);
	bio_put(bio);
}

static void swap_slot_free_notify(struct page *page)
{
	struct swap_info_struct *sis;
	struct gendisk *disk;
	swp_entry_t entry;

	/*
	 * There is no guarantee that the page is in swap cache - the software
	 * suspend code (at least) uses end_swap_bio_read() against a non-
	 * swapcache page.  So we must check PG_swapcache before proceeding with
	 * this optimization.
	 */
	if (unlikely(!PageSwapCache(page)))
		return;

	sis = page_swap_info(page);
	if (!(sis->flags & SWP_BLKDEV))
		return;

	/*
	 * The swap subsystem performs lazy swap slot freeing,
	 * expecting that the page will be swapped out again.
	 * So we can avoid an unnecessary write if the page
	 * isn't redirtied.
	 * This is good for real swap storage because we can
	 * reduce unnecessary I/O and enhance wear-leveling
	 * if an SSD is used as the as swap device.
	 * But if in-memory swap device (eg zram) is used,
	 * this causes a duplicated copy between uncompressed
	 * data in VM-owned memory and compressed data in
	 * zram-owned memory.  So let's free zram-owned memory
	 * and make the VM-owned decompressed page *dirty*,
	 * so the page should be swapped out somewhere again if
	 * we again wish to reclaim it.
	 */
	disk = sis->bdev->bd_disk;
	entry.val = page_private(page);
	if (disk->fops->swap_slot_free_notify &&
			__swap_count(sis, entry) == 1) {
		unsigned long offset;

		offset = swp_offset(entry);

		SetPageDirty(page);
		disk->fops->swap_slot_free_notify(sis->bdev,
				offset);
	}
}

static void end_swap_bio_read(struct bio *bio)
{
	struct page *page = bio_first_page_all(bio);
	struct task_struct *waiter = bio->bi_private;

	if (bio->bi_status) {
		SetPageError(page);
		ClearPageUptodate(page);
		pr_alert("Read-error on swap-device (%u:%u:%llu)\n",
			 MAJOR(bio_dev(bio)), MINOR(bio_dev(bio)),
			 (unsigned long long)bio->bi_iter.bi_sector);
		goto out;
	}

	SetPageUptodate(page);
	swap_slot_free_notify(page);
out:
	unlock_page(page);
	WRITE_ONCE(bio->bi_private, NULL);
	bio_put(bio);
	wake_up_process(waiter);
	put_task_struct(waiter);
}

int generic_swapfile_activate(struct swap_info_struct *sis,
				struct file *swap_file,
				sector_t *span)
{
	struct address_space *mapping = swap_file->f_mapping;
	struct inode *inode = mapping->host;
	unsigned blocks_per_page;
	unsigned long page_no;
	unsigned blkbits;
	sector_t probe_block;
	sector_t last_block;
	sector_t lowest_block = -1;
	sector_t highest_block = 0;
	int nr_extents = 0;
	int ret;

	blkbits = inode->i_blkbits;
	blocks_per_page = PAGE_SIZE >> blkbits;

	/*
	 * Map all the blocks into the extent list.  This code doesn't try
	 * to be very smart.
	 */
	probe_block = 0;
	page_no = 0;
	last_block = i_size_read(inode) >> blkbits;
	while ((probe_block + blocks_per_page) <= last_block &&
			page_no < sis->max) {
		unsigned block_in_page;
		sector_t first_block;

		cond_resched();

		first_block = probe_block;
		ret = bmap(inode, &first_block);
		if (ret || !first_block)
			goto bad_bmap;

		/*
		 * It must be PAGE_SIZE aligned on-disk
		 */
		if (first_block & (blocks_per_page - 1)) {
			probe_block++;
			goto reprobe;
		}

		for (block_in_page = 1; block_in_page < blocks_per_page;
					block_in_page++) {
			sector_t block;

			block = probe_block + block_in_page;
			ret = bmap(inode, &block);
			if (ret || !block)
				goto bad_bmap;

			if (block != first_block + block_in_page) {
				/* Discontiguity */
				probe_block++;
				goto reprobe;
			}
		}

		first_block >>= (PAGE_SHIFT - blkbits);
		if (page_no) {	/* exclude the header page */
			if (first_block < lowest_block)
				lowest_block = first_block;
			if (first_block > highest_block)
				highest_block = first_block;
		}

		/*
		 * We found a PAGE_SIZE-length, PAGE_SIZE-aligned run of blocks
		 */
		ret = add_swap_extent(sis, page_no, 1, first_block);
		if (ret < 0)
			goto out;
		nr_extents += ret;
		page_no++;
		probe_block += blocks_per_page;
reprobe:
		continue;
	}
	ret = nr_extents;
	*span = 1 + highest_block - lowest_block;
	if (page_no == 0)
		page_no = 1;	/* force Empty message */
	sis->max = page_no;
	sis->pages = page_no - 1;
	sis->highest_bit = page_no - 1;
out:
	return ret;
bad_bmap:
	pr_err("swapon: swapfile has holes\n");
	ret = -EINVAL;
	goto out;
}

/*
 * Number of pages each kcompressd thread may have queued. 0 stops queueing
 * new pages, so kswapd compresses them itself. Opt-in via vm.kcompressd,
 * default off.
 */
int vm_kcompressd __read_mostly;

#ifdef CONFIG_KCOMPRESSD_STATS
struct kcompressd_stats {
	spinlock_t lock;
	unsigned long queued;
	unsigned long worker;
	unsigned long assisted;
	unsigned long fallback;
	unsigned int peak;
};

static struct kcompressd_stats kcompressd_stats[MAX_NUMNODES];

static int __init kcompressd_stats_init(void)
{
	int nid;

	for (nid = 0; nid < MAX_NUMNODES; nid++)
		spin_lock_init(&kcompressd_stats[nid].lock);
	return 0;
}
early_initcall(kcompressd_stats_init);

static int kcompressd_show(struct seq_file *m, void *v)
{
	int nid;

	seq_printf(m, "limit %d\n", READ_ONCE(vm_kcompressd));
	get_online_mems();
	for_each_node_state(nid, N_MEMORY) {
		pg_data_t *pgdat = NODE_DATA(nid);
		struct kcompressd_stats *stats = &kcompressd_stats[nid];
		unsigned long queued, worker, assisted, fallback;
		unsigned int peak, depth = 0;
		unsigned long flags;
		bool running = false;
		int hid;

		spin_lock_irqsave(&stats->lock, flags);
		queued = stats->queued;
		worker = stats->worker;
		assisted = stats->assisted;
		fallback = stats->fallback;
		peak = stats->peak;
		spin_unlock_irqrestore(&stats->lock, flags);

		for (hid = 0; hid < MAX_KCOMPRESSD_THREADS; hid++) {
			if (!READ_ONCE(pgdat->kcompressd[hid]))
				continue;
			running = true;
			depth += kfifo_len(&pgdat->kcompress_fifo[hid]) /
				 sizeof(struct page *);
		}

		seq_printf(m, "node %d running %d depth %u peak %u\n",
			   nid, running, depth, peak);
		seq_printf(m, "queued %lu worker %lu assisted %lu fallback %lu\n",
			   queued, worker, assisted, fallback);
	}
	put_online_mems();
	return 0;
}

static int __init kcompressd_proc_init(void)
{
	proc_create_single("kcompressd", 0400, NULL, kcompressd_show);
	return 0;
}
late_initcall(kcompressd_proc_init);

static inline void kcompressd_account_store(pg_data_t *pgdat, int hid,
					    bool queued, bool assisted)
{
	struct kcompressd_stats *stats = &kcompressd_stats[pgdat->node_id];
	unsigned long flags;

	spin_lock_irqsave(&stats->lock, flags);
	if (queued) {
		unsigned int depth;

		depth = kfifo_len(&pgdat->kcompress_fifo[hid]) /
			sizeof(struct page *);
		stats->queued++;
		stats->peak = max(stats->peak, depth);
	} else {
		stats->fallback++;
	}
	if (assisted)
		stats->assisted++;
	spin_unlock_irqrestore(&stats->lock, flags);
}

static inline void kcompressd_account_worker(pg_data_t *pgdat)
{
	struct kcompressd_stats *stats = &kcompressd_stats[pgdat->node_id];
	unsigned long flags;

	spin_lock_irqsave(&stats->lock, flags);
	stats->worker++;
	spin_unlock_irqrestore(&stats->lock, flags);
}
#else
static inline void kcompressd_account_store(pg_data_t *pgdat, int hid,
					    bool queued, bool assisted) { }
static inline void kcompressd_account_worker(pg_data_t *pgdat) { }
#endif

static bool swap_sched_async_compress(struct page *page)
{
	struct swap_info_struct *sis;
	pg_data_t *pgdat = page_pgdat(page);
	static atomic_t rr_cursor = ATOMIC_INIT(0);
	unsigned int start_hid, i, limit;
	unsigned long flags;
	int hid;

	limit = READ_ONCE(vm_kcompressd) * sizeof(page);
	if (!limit)
		return false;

	if (!current_is_kswapd())
		return false;

	if (!PageAnon(page))
		return false;

	sis = page_swap_info(page);
	/* BIO-based zram does not advertise SWP_SYNCHRONOUS_IO. */
	if (!(READ_ONCE(sis->flags) & SWP_BLKDEV) ||
	    !(READ_ONCE(sis->bdev->bd_disk->flags) & GENHD_FL_COMPRESSED_RAM))
		return false;

	/*
	 * bdev_write_page() expects a page that is not under writeback.
	 * The queue marks pages writeback before enqueueing (below), so
	 * only queue for devices without rw_page, where the worker always
	 * takes the bio path in __swap_writepage().
	 */
	if (sis->bdev->bd_disk->fops->rw_page)
		return false;

	/*
	 * Mark the page writeback and take a reference before it becomes
	 * visible in the fifo. The page stays locked while queued: lock
	 * ownership transfers from kswapd to the worker, which runs
	 * __swap_writepage() on the locked page. Unlocking here would
	 * let swapoff/migration take the lock and then wait for this
	 * writeback while the worker waits for the lock. With the page
	 * locked and under writeback, reclaim putbacks it untouched,
	 * fault-in and swapoff wait on the lock, and nobody can free,
	 * rewrite or requeue it behind the worker.
	 */
	set_page_writeback(page);
	get_page(page);

	start_hid = (unsigned int)atomic_inc_return(&rr_cursor) %
		    MAX_KCOMPRESSD_THREADS;
	for (i = 0; i < MAX_KCOMPRESSD_THREADS; i++) {
		bool queued = false;

		hid = (start_hid + i) % MAX_KCOMPRESSD_THREADS;
		spin_lock_irqsave(&pgdat->kcompress_fifo_lock[hid], flags);
		if (unlikely(!READ_ONCE(pgdat->kcompressd[hid]))) {
			spin_unlock_irqrestore(&pgdat->kcompress_fifo_lock[hid], flags);
			continue;
		}

		if (kfifo_len(&pgdat->kcompress_fifo[hid]) < limit &&
		    kfifo_avail(&pgdat->kcompress_fifo[hid]) >= sizeof(page))
			queued = kfifo_in(&pgdat->kcompress_fifo[hid], &page,
					  sizeof(page));
		if (queued)
			kcompressd_account_store(pgdat, hid, true, false);
		spin_unlock_irqrestore(&pgdat->kcompress_fifo_lock[hid], flags);
		if (queued) {
			wake_up_interruptible(&pgdat->kcompressd_wait[hid]);
			return true;
		}
	}

	/* No queue took the page; it is still locked by kswapd. */
	end_page_writeback(page);
	put_page(page);
	kcompressd_account_store(pgdat, 0, false, false);
	return false;
}

/*
 * We may have stale swap cache pages in memory: notice
 * them here and get rid of the unnecessary final write.
 */
int swap_writepage(struct page *page, struct writeback_control *wbc)
{
	int ret = 0;

	if (try_to_free_swap(page)) {
		unlock_page(page);
		goto out;
	}
	if (frontswap_store(page) == 0) {
		set_page_writeback(page);
		unlock_page(page);
		end_page_writeback(page);
		goto out;
	}

	/*
	 * Compression within zswap and zram might block rmap, unmap
	 * of both file and anon pages, try to do compression async
	 * if possible
	 */
	/*
	 * On success the page is queued locked and under writeback;
	 * reclaim's PAGE_SUCCESS/keep path putbacks it without unlocking,
	 * and the kcompressd worker completes the write exactly once.
	 */
	if (swap_sched_async_compress(page))
		return 0;

	ret = __swap_writepage(page, wbc, end_swap_bio_write);
out:
	return ret;
}

/*
 * Complete one queued page. It arrives locked and under writeback (see
 * swap_sched_async_compress()); __swap_writepage() unlocks it and the
 * bio completion ends the writeback, exactly as on the synchronous
 * path. The queue reference only has to keep the page alive until the
 * bio is submitted.
 */
static void kcompressd_write_page(struct page *page,
				  struct writeback_control *wbc)
{
	VM_BUG_ON_PAGE(!PageLocked(page), page);
	VM_BUG_ON_PAGE(!PageWriteback(page), page);
	if (unlikely(!PageSwapCache(page))) {
		/* Cannot happen while the queue holds the lock. */
		end_page_writeback(page);
		unlock_page(page);
		put_page(page);
		return;
	}
	__swap_writepage(page, wbc, end_swap_bio_write);
	put_page(page);
}

static int kcompressd(void *p)
{
	struct kcompressd_data *kcd = (struct kcompressd_data *)p;
	pg_data_t *pgdat = kcd->pgdat;
	int hid = kcd->hid;
	struct page *page;
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_NONE,
		.nr_to_write = SWAP_CLUSTER_MAX,
		.range_start = 0,
		.range_end = LLONG_MAX,
		.for_reclaim = 1,
	};

	/*
	 * Like kswapd, the worker allocates in the zram write path and
	 * must not recurse into direct reclaim and wait on pages queued
	 * to itself. Deliberately no PF_KSWAPD: current_is_kswapd()
	 * gates queueing and reclaim throttling on being the node
	 * kswapd, which this thread is not.
	 */
	current->flags |= PF_MEMALLOC | PF_SWAPWRITE;
	set_freezable();

	/*
	 * Drain the queue even after kthread_should_stop(): every queued
	 * page is PageLocked and under writeback and must go through
	 * __swap_writepage() exactly once, otherwise it stays locked on
	 * the LRU forever. No new items can arrive once kswapd is
	 * stopped, which kswapd_stop() guarantees before stopping us.
	 */
	while (!kthread_should_stop() ||
	       !kfifo_is_empty(&pgdat->kcompress_fifo[hid])) {
		wait_event_interruptible(pgdat->kcompressd_wait[hid],
				!kfifo_is_empty(&pgdat->kcompress_fifo[hid]) ||
				kthread_should_stop() ||
				freezing(current));
		try_to_freeze();

		while (!kfifo_is_empty(&pgdat->kcompress_fifo[hid])) {
			if (kfifo_out(&pgdat->kcompress_fifo[hid],
				      &page, sizeof(page))) {
				kcompressd_write_page(page, &wbc);
				kcompressd_account_worker(pgdat);
				cond_resched();
			}
		}
	}

	current->flags &= ~(PF_MEMALLOC | PF_SWAPWRITE);
	kfree(kcd);
	return 0;
}

/*
 * Drain leftover queue items after the worker has stopped, e.g. pages
 * enqueued in the race window between the worker's last queue check and
 * its exit. Every queued page is PageLocked and under writeback and must
 * complete
 * __swap_writepage() exactly once. Call only when no producer can enqueue
 * anymore (kswapd already stopped) or the entry is already detached
 * (kcompressd[hid] == NULL).
 */
static void kcompressd_drain_queue(pg_data_t *pgdat, int hid)
{
	struct page *page;
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_NONE,
		.nr_to_write = SWAP_CLUSTER_MAX,
		.range_start = 0,
		.range_end = LLONG_MAX,
		.for_reclaim = 1,
	};

	if (!kfifo_initialized(&pgdat->kcompress_fifo[hid]))
		return;

	while (!kfifo_is_empty(&pgdat->kcompress_fifo[hid])) {
		if (!kfifo_out(&pgdat->kcompress_fifo[hid],
				&page, sizeof(page)))
			break;
		kcompressd_write_page(page, &wbc);
		kcompressd_account_worker(pgdat);
		cond_resched();
	}
}

void kcompressd_run(int nid)
{
	pg_data_t *pgdat = NODE_DATA(nid);
	struct kcompressd_data *kcd;
	struct task_struct *worker;
	int ret;
	int hid;

	if (!IS_ENABLED(CONFIG_ZRAM))
		return;

	for (hid = 0; hid < MAX_KCOMPRESSD_THREADS; hid++) {
		kcd = kmalloc(sizeof(*kcd), GFP_KERNEL);
		if (!kcd) {
			ret = -ENOMEM;
			goto fail;
		}
		kcd->pgdat = pgdat;
		kcd->hid = hid;

		ret = kfifo_alloc(&pgdat->kcompress_fifo[hid],
				KCOMPRESS_FIFO_SIZE * sizeof(struct page *),
				GFP_KERNEL);
		if (ret) {
			kfree(kcd);
			goto fail;
		}

		worker = kthread_create_on_node(kcompressd, kcd, nid,
					"kcompressd%d-%d", nid, hid);
		if (IS_ERR(worker)) {
			ret = (int)PTR_ERR(worker);
			kfree(kcd);
			kfifo_free(&pgdat->kcompress_fifo[hid]);
			goto fail;
		}

		wake_up_process(worker);
		spin_lock_irq(&pgdat->kcompress_fifo_lock[hid]);
		WRITE_ONCE(pgdat->kcompressd[hid], worker);
		spin_unlock_irq(&pgdat->kcompress_fifo_lock[hid]);
	}
	return;
fail:
	kcompressd_stop(nid);
	pr_warn("kcompressd%d: setup failed (%d), using synchronous swapout\n",
		nid, ret);
}

void kcompressd_stop(int nid)
{
	pg_data_t *pgdat = NODE_DATA(nid);
	unsigned long flags;
	int hid;

	for (hid = 0; hid < MAX_KCOMPRESSD_THREADS; hid++) {
		struct task_struct *worker;

		spin_lock_irqsave(&pgdat->kcompress_fifo_lock[hid], flags);
		worker = READ_ONCE(pgdat->kcompressd[hid]);
		WRITE_ONCE(pgdat->kcompressd[hid], NULL);
		spin_unlock_irqrestore(&pgdat->kcompress_fifo_lock[hid], flags);
		if (worker)
			kthread_stop(worker);

		/* Finish leftover writes even if threadfn never ran. */
		kcompressd_drain_queue(pgdat, hid);
		if (kfifo_initialized(&pgdat->kcompress_fifo[hid]))
			kfifo_free(&pgdat->kcompress_fifo[hid]);
	}
}

static inline void count_swpout_vm_event(struct page *page)
{
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	if (unlikely(PageTransHuge(page)))
		count_vm_event(THP_SWPOUT);
#endif
	count_vm_events(PSWPOUT, hpage_nr_pages(page));
}

int __swap_writepage(struct page *page, struct writeback_control *wbc,
		bio_end_io_t end_write_func)
{
	struct bio *bio;
	int ret;
	struct swap_info_struct *sis = page_swap_info(page);

	VM_BUG_ON_PAGE(!PageSwapCache(page), page);
	if (sis->flags & SWP_FILE) {
		struct kiocb kiocb;
		struct file *swap_file = sis->swap_file;
		struct address_space *mapping = swap_file->f_mapping;
		struct bio_vec bv = {
			.bv_page = page,
			.bv_len  = PAGE_SIZE,
			.bv_offset = 0
		};
		struct iov_iter from;

		iov_iter_bvec(&from, ITER_BVEC | WRITE, &bv, 1, PAGE_SIZE);
		init_sync_kiocb(&kiocb, swap_file);
		kiocb.ki_pos = page_file_offset(page);

		set_page_writeback(page);
		unlock_page(page);
		ret = mapping->a_ops->direct_IO(&kiocb, &from);
		if (ret == PAGE_SIZE) {
			count_vm_event(PSWPOUT);
			ret = 0;
		} else {
			/*
			 * In the case of swap-over-nfs, this can be a
			 * temporary failure if the system has limited
			 * memory for allocating transmit buffers.
			 * Mark the page dirty and avoid
			 * rotate_reclaimable_page but rate-limit the
			 * messages but do not flag PageError like
			 * the normal direct-to-bio case as it could
			 * be temporary.
			 */
			set_page_dirty(page);
			ClearPageReclaim(page);
			pr_err_ratelimited("Write error on dio swapfile (%llu)\n",
					   page_file_offset(page));
		}
		end_page_writeback(page);
		return ret;
	}

	ret = bdev_write_page(sis->bdev, map_swap_page(page, &sis->bdev),
			      page, wbc);
	if (!ret) {
		count_swpout_vm_event(page);
		return 0;
	}

	ret = 0;
	bio = get_swap_bio(GFP_NOIO, page, end_write_func);
	if (bio == NULL) {
		set_page_dirty(page);
		/*
		 * A page queued to kcompressd arrives already under
		 * writeback; end it here, while the page is still
		 * locked, or it would stay under writeback forever.
		 * Synchronous callers have not set writeback yet.
		 */
		if (PageWriteback(page))
			end_page_writeback(page);
		unlock_page(page);
		ret = -ENOMEM;
		goto out;
	}
	bio->bi_opf = REQ_OP_WRITE | REQ_SWAP | wbc_to_write_flags(wbc);
	bio_associate_blkcg_from_page(bio, page);
	count_swpout_vm_event(page);
	set_page_writeback(page);
	unlock_page(page);
	submit_bio(bio);
out:
	return ret;
}

int swap_readpage(struct page *page, bool synchronous)
{
	struct bio *bio;
	int ret = 0;
	struct swap_info_struct *sis = page_swap_info(page);
	blk_qc_t qc;
	struct gendisk *disk;
	unsigned long pflags;

	VM_BUG_ON_PAGE(!PageSwapCache(page) && !synchronous, page);
	VM_BUG_ON_PAGE(!PageLocked(page), page);
	VM_BUG_ON_PAGE(PageUptodate(page), page);

	/*
	 * Count submission time as memory stall. When the device is congested,
	 * or the submitting cgroup IO-throttled, submission can be a
	 * significant part of overall IO time.
	 */
	psi_memstall_enter(&pflags);

	if (frontswap_load(page) == 0) {
		SetPageUptodate(page);
		unlock_page(page);
		goto out;
	}

	if (sis->flags & SWP_FILE) {
		struct file *swap_file = sis->swap_file;
		struct address_space *mapping = swap_file->f_mapping;

		ret = mapping->a_ops->readpage(swap_file, page);
		if (!ret)
			count_vm_event(PSWPIN);
		goto out;
	}

        if (sis->flags & SWP_SYNCHRONOUS_IO) {
		ret = bdev_read_page(sis->bdev, map_swap_page(page, &sis->bdev), page);
		if (!ret) {
			if (trylock_page(page)) {
				swap_slot_free_notify(page);
				unlock_page(page);
			}

			count_vm_event(PSWPIN);
			goto out;
		}
	}

	ret = 0;
	bio = get_swap_bio(GFP_KERNEL, page, end_swap_bio_read);
	if (bio == NULL) {
		unlock_page(page);
		ret = -ENOMEM;
		goto out;
	}
	disk = bio->bi_disk;
	/*
	 * Keep this task valid during swap readpage because the oom killer may
	 * attempt to access it in the page fault retry time check.
	 */
	get_task_struct(current);
	bio->bi_private = current;
	bio_set_op_attrs(bio, REQ_OP_READ, 0);
	count_vm_event(PSWPIN);
	bio_get(bio);
	qc = submit_bio(bio);
	while (synchronous) {
		set_current_state(TASK_UNINTERRUPTIBLE);
		if (!READ_ONCE(bio->bi_private))
			break;

		if (!blk_poll(disk->queue, qc))
			break;
	}
	__set_current_state(TASK_RUNNING);
	bio_put(bio);

out:
	psi_memstall_leave(&pflags);
	return ret;
}

int swap_set_page_dirty(struct page *page)
{
	struct swap_info_struct *sis = page_swap_info(page);

	if (sis->flags & SWP_FILE) {
		struct address_space *mapping = sis->swap_file->f_mapping;

		VM_BUG_ON_PAGE(!PageSwapCache(page), page);
		return mapping->a_ops->set_page_dirty(page);
	} else {
		return __set_page_dirty_no_writeback(page);
	}
}
