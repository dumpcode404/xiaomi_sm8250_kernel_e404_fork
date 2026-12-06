// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019-2023 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

#define pr_fmt(fmt) "simple_lmk: " fmt

#include <linux/freezer.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/oom.h>
#include <linux/sched/mm.h>
#include <linux/sort.h>
#include <linux/swap.h>
#include <uapi/linux/sched/types.h>

/* The minimum number of pages to free per reclaim */
#define MIN_FREE_PAGES (CONFIG_ANDROID_SIMPLE_LMK_MINFREE * SZ_1M / PAGE_SIZE)

/* Upper bound for a single adaptive reclaim so one burst is covered at once */
#define MAX_FREE_PAGES ((256UL * SZ_1M) / PAGE_SIZE)

/* Quiet period between order-0 reclaim passes; bypassed when critical */
#define RECLAIM_COOLDOWN msecs_to_jiffies(CONFIG_ANDROID_SIMPLE_LMK_COOLDOWN_MSEC)

/* Normal passes only target cached/empty tiers (adj >= 900);
 * anything in use (foreground/visible/perceptible/services)
 * is off-limits unless memory is critical. */
#define PROTECT_ADJ 900

/* Kill up to this many victims per reclaim */
#define MAX_VICTIMS 1024

/* Max consecutive passes deferred to swap before killing anyway */
#define SWAP_DEFER_MAX 3

/* Quiet period after a pass that found no victims (see reclaim thread) */
#define SLMK_NO_KILL_BACKOFF_MSEC 100

/* Timeout in jiffies for each reclaim */
#define RECLAIM_EXPIRES msecs_to_jiffies(CONFIG_ANDROID_SIMPLE_LMK_TIMEOUT_MSEC)

struct victim_info {
	struct task_struct *tsk;
	struct mm_struct *mm;
	unsigned long size;
	/* Pages not recently referenced (size minus sampled hot pages) */
	unsigned long cold_size;
	/* Consecutive cold aging samples (0 = young/protected) */
	unsigned long cold_streak;
	short adj;
};

/*
 * Per-mm aging state, the process-level analogue of MGLRU's
 * generations: cold_streak counts consecutive cold samples (the
 * process is in the "oldest generation" after several), and
 * last_hot timestamps the last hot sample so the process stays
 * protected for a min_ttl-like window afterwards. Entries are
 * keyed by (mm, start_code), created on first sample, evicted
 * round-robin, and removed from simple_lmk_mm_freed().
 */
#define SLMK_AGE_ENTRIES 128
#define SLMK_MIN_TTL_MSEC 5000

struct mm_age_entry {
	struct mm_struct *mm;
	unsigned long start_code;
	unsigned long last_hot;
	unsigned long cold_streak;
};

static struct mm_age_entry mm_age_table[SLMK_AGE_ENTRIES];
static DEFINE_SPINLOCK(mm_age_lock);
static unsigned int mm_age_cursor;

/* Caller holds mm_age_lock. */
static struct mm_age_entry *mm_age_find(struct mm_struct *mm,
					unsigned long start_code)
{
	int i;

	for (i = 0; i < SLMK_AGE_ENTRIES; i++) {
		struct mm_age_entry *e = &mm_age_table[i];

		if (e->mm == mm && e->start_code == start_code)
			return e;
	}
	return NULL;
}

/* Caller holds mm_age_lock. */
static struct mm_age_entry *mm_age_create(struct mm_struct *mm,
					  unsigned long start_code)
{
	struct mm_age_entry *e = &mm_age_table[mm_age_cursor];

	mm_age_cursor = (mm_age_cursor + 1) % SLMK_AGE_ENTRIES;
	memset(e, 0, sizeof(*e));
	e->mm = mm;
	e->start_code = start_code;
	return e;
}

/*
 * Fold one aging sample into @mm's state and return its effective
 * cold streak (0 when protected by the TTL window). A sample is hot
 * when more than a quarter of its pages were recently referenced.
 */
static unsigned long mm_age_update(struct mm_struct *mm,
				   unsigned long start_code,
				   unsigned long hot, unsigned long total)
{
	struct mm_age_entry *e;
	unsigned long streak;
	unsigned long flags;

	spin_lock_irqsave(&mm_age_lock, flags);
	e = mm_age_find(mm, start_code);
	if (!e)
		e = mm_age_create(mm, start_code);

	if (total && hot * 4 > total) {
		e->cold_streak = 0;
		e->last_hot = jiffies;
	} else if (e->cold_streak < 3) {
		e->cold_streak++;
	}

	streak = e->cold_streak;
	if (e->last_hot &&
	    time_before(jiffies, e->last_hot +
			msecs_to_jiffies(SLMK_MIN_TTL_MSEC)))
		streak = 0;
	spin_unlock_irqrestore(&mm_age_lock, flags);
	return streak;
}

static void mm_age_remove(struct mm_struct *mm)
{
	struct mm_age_entry *e;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&mm_age_lock, flags);
	for (i = 0; i < SLMK_AGE_ENTRIES; i++) {
		e = &mm_age_table[i];
		if (e->mm == mm)
			memset(e, 0, sizeof(*e));
	}
	spin_unlock_irqrestore(&mm_age_lock, flags);
}

static struct victim_info victims[MAX_VICTIMS] __cacheline_aligned_in_smp;
static struct task_struct *task_bucket[SHRT_MAX + 1] __cacheline_aligned;
static DECLARE_WAIT_QUEUE_HEAD(oom_waitq);
static DECLARE_WAIT_QUEUE_HEAD(reaper_waitq);
static DECLARE_COMPLETION(reclaim_done);
static __cacheline_aligned_in_smp DEFINE_RWLOCK(mm_free_lock);
static int nr_victims;
static bool reclaim_active;
static atomic_t needs_reclaim = ATOMIC_INIT(0);
static atomic_t needs_reap = ATOMIC_INIT(0);
static atomic_t nr_killed = ATOMIC_INIT(0);
/* Lockless hints latched from the reclaim path for the killer thread */
static atomic_t hint_order = ATOMIC_INIT(0);
static atomic_t hint_direct = ATOMIC_INIT(0);
static atomic_t init_done = ATOMIC_INIT(0);
static unsigned long last_kill_jiffies;
static unsigned long no_kill_until;
static int no_kill_streak;
static int suppressed_streak;
static int episode_kills;
/* Consecutive passes where killing was deferred to swap instead */
static int swap_defer_streak;

static int victim_cmp(const void *lhs_ptr, const void *rhs_ptr)
{
	const struct victim_info *lhs = (typeof(lhs))lhs_ptr;
	const struct victim_info *rhs = (typeof(rhs))rhs_ptr;

	return rhs->size - lhs->size;
}

/* Strict adj order first; within a tier, the process with the most
 * cold (not recently referenced) pages goes first. */
static int victim_cmp_adj_cold(const void *lhs_ptr, const void *rhs_ptr)
{
	const struct victim_info *lhs = (typeof(lhs))lhs_ptr;
	const struct victim_info *rhs = (typeof(rhs))rhs_ptr;

	if (lhs->adj != rhs->adj)
		return rhs->adj - lhs->adj;
	if (rhs->cold_streak != lhs->cold_streak)
		return rhs->cold_streak > lhs->cold_streak ? 1 : -1;
	if (rhs->cold_size != lhs->cold_size)
		return rhs->cold_size - lhs->cold_size;
	return rhs->size - lhs->size;
}

static void victim_swap(void *lhs_ptr, void *rhs_ptr, int size)
{
	struct victim_info *lhs = (typeof(lhs))lhs_ptr;
	struct victim_info *rhs = (typeof(rhs))rhs_ptr;

	swap(*lhs, *rhs);
}

static unsigned long get_total_mm_pages(struct mm_struct *mm)
{
	unsigned long pages = 0;
	int i;

	for (i = 0; i < NR_MM_COUNTERS; i++)
		pages += get_mm_counter(mm, i);

	return pages;
}

/*
 * MGLRU-style aging sweep over @mm: count present pages with the young
 * bit set. Returns an estimate of hot pages scaled to @total_size
 * (the sum of the mm counters).
 *
 * Read-only on purpose: the young bits are not cleared, so the sweep
 * cannot make freshly launched apps look cold to reclaim (which
 * would bounce their pages out and refault them during launch).
 * The caller must guarantee @mm stays alive (mmget) and must NOT
 * hold rcu_read_lock() across the call. VMAs are visited one at a
 * time via lock_vma_under_rcu() (the arm64 fault path's entry
 * point, backed by mm_mt in RCU mode) with a brief mmap_read_lock +
 * find_vma() fallback per VMA, so no mmap lock is held across the
 * walk and sampled processes' writers are not blocked by the
 * sweep; cond_resched() between VMAs/PMDs keeps it preemptible.
 * The per-PMD ptl mirrors the pattern in mm/madvise.c. Work is
 * bounded per-mm (examined present
 * pages, adaptive early stop once the hot ratio is decisive) and by
 * the caller's candidate budget.
 */
#define SLMK_SAMPLE_MAX_PAGES (256UL << 10)
#define SLMK_SAMPLE_EARLY_PAGES 8192UL

/* Walk one VMA's PMDs counting young pages. Caller holds the VMA
 * stable (per-VMA read lock or mmap_read_lock) and *done is set when
 * the examined-page limit is reached. */
static void mm_hot_walk_vma(struct mm_struct *mm, struct vm_area_struct *vma,
			    unsigned long *hot, unsigned long *examined,
			    unsigned long limit, bool *done)
{
	unsigned long addr = vma->vm_start;
	unsigned long vend = vma->vm_end;

	while (addr < vend && !*done) {
		pgd_t *pgd = pgd_offset(mm, addr);
		pud_t *pud;
		pmd_t *pmd;
		spinlock_t *ptl;
		unsigned long next;

		if (pgd_none(*pgd)) {
			addr = pgd_addr_end(addr, vend);
			continue;
		}
		pud = pud_offset(pgd, addr);
		if (pud_none(*pud) || pud_bad(*pud)) {
			addr = pud_addr_end(addr, vend);
			continue;
		}
#ifdef CONFIG_TRANSPARENT_HUGEPAGE_PUD
		if (pud_trans_huge(*pud)) {
			addr = pud_addr_end(addr, vend);
			continue;
		}
#endif
		pmd = pmd_offset(pud, addr);
		next = pmd_addr_end(addr, vend);

		/*
		 * Lock first, then classify: a concurrent fault
		 * in this mm (also under mmap_read_lock) can
		 * install or split a huge PMD between a lockless
		 * check and pte_offset_map_lock(), which would
		 * then walk garbage as if it were a PTE table.
		 */
		ptl = pmd_lock(mm, pmd);
		if (pmd_none(*pmd) || pmd_bad(*pmd) ||
		    pmd_devmap(*pmd)) {
			spin_unlock(ptl);
			addr = next;
			continue;
		}
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
		if (pmd_trans_huge(*pmd)) {
			if (pmd_young(*pmd))
				*hot += HPAGE_PMD_NR;
			*examined += HPAGE_PMD_NR;
			spin_unlock(ptl);
			cond_resched();
			addr = next;
			if (*examined >= limit)
				*done = true;
			continue;
		}
#endif
		{
			pte_t *pte, *orig_pte;
			unsigned long cur;

			orig_pte = pte = pte_offset_map(pmd, addr);
			for (cur = addr; cur < next;
			     cur += PAGE_SIZE, pte++) {
				pte_t ptent = *pte;

				if (!pte_present(ptent) ||
				    pte_special(ptent))
					continue;
				(*examined)++;
				if (pte_young(ptent))
					(*hot)++;
				if (*examined >= limit) {
					*done = true;
					break;
				}
				/*
				 * Decisive early stop: once enough
				 * pages were sampled and the hot
				 * ratio is clearly low or high, the
				 * scaled estimate below is plenty
				 * for ordering purposes.
				 */
				if (*examined >= SLMK_SAMPLE_EARLY_PAGES &&
				    (*hot * 4 < *examined ||
				     *hot * 2 > *examined)) {
					*done = true;
					break;
				}
			}
			pte_unmap(orig_pte);
			spin_unlock(ptl);
			addr = next;
			cond_resched();
		}
	}
}

static unsigned long mm_hot_pages(struct mm_struct *mm,
				  unsigned long total_size,
				  unsigned long *budget)
{
	unsigned long hot = 0, examined = 0;
	unsigned long limit = min(SLMK_SAMPLE_MAX_PAGES, *budget);
	unsigned long addr = 0;
	bool done = false;

	/*
	 * Iterate VMAs locklessly where possible: with mm_mt in RCU
	 * mode, lock_vma_under_rcu() (the same entry the arm64 fault
	 * path uses) hands us one VMA read-locked at a time, so no
	 * mmap lock is held across the walk and sampled processes'
	 * mmap writers are not blocked by the sweep. Fall back to a
	 * brief mmap_read_lock + find_vma() whenever the RCU attempt
	 * fails (hole, contention, detached), exactly like the fault
	 * path does. Each iteration advances addr to the VMA end, so
	 * termination does not depend on which path served it.
	 */
	while (!done) {
		struct vm_area_struct *vma = NULL;
		unsigned long vend;

#ifdef CONFIG_PER_VMA_LOCK
		vma = lock_vma_under_rcu(mm, addr);
		if (vma) {
			vend = vma->vm_end;
			mm_hot_walk_vma(mm, vma, &hot, &examined, limit,
					&done);
			vma_end_read(vma);
			addr = vend;
			cond_resched();
			continue;
		}
#endif
		mmap_read_lock(mm);
		vma = find_vma(mm, addr);
		if (!vma) {
			mmap_read_unlock(mm);
			break;
		}
		vend = vma->vm_end;
		mm_hot_walk_vma(mm, vma, &hot, &examined, limit, &done);
		addr = vend;
		mmap_read_unlock(mm);
		cond_resched();
	}

	if (*budget > examined)
		*budget -= examined;
	else
		*budget = 0;

	if (!examined || !total_size)
		return 0;
	hot = hot * total_size / examined;
	return min(hot, total_size);
}

/* Bound the total sampling work per reclaim pass: at most this many
 * candidates, and at most this many present pages examined across
 * all of them (the per-mm cap is SLMK_SAMPLE_MAX_PAGES). */
#define SLMK_MAX_SAMPLES 8
#define SLMK_SAMPLE_PASS_MAX_PAGES (64UL << 10)

/* 12.5% of RAM still free means the burst already recovered */
static bool mem_low(long avail, unsigned long total)
{
	if (avail < 0)
		return true;

	return avail < (long)(total >> 3);
}

/* 6.25% left is dire enough to ignore the cooldown entirely */
static bool mem_critical(long avail, unsigned long total)
{
	if (avail < 0)
		return true;

	return avail < (long)(total >> 4);
}

/* Aim one pass at refilling back up to the low threshold */
static unsigned long kill_target(long avail, unsigned long total)
{
	unsigned long low = total >> 3;
	unsigned long max_batch = max_t(unsigned long, MIN_FREE_PAGES,
					MAX_FREE_PAGES);
	unsigned long shortfall;

	if (avail < 0)
		return MIN_FREE_PAGES;

	if ((unsigned long)avail >= low)
		return MIN_FREE_PAGES;

	shortfall = low - (unsigned long)avail;

	return clamp_t(unsigned long, shortfall, MIN_FREE_PAGES, max_batch);
}

static unsigned long find_victims(int *vindex, unsigned long target_pages,
				  short min_adj_floor, bool direct)
{
	short i, min_adj = SHRT_MAX, max_adj = 0;
	unsigned long pages_found = 0;
	struct task_struct *tsk;

	rcu_read_lock();
	for_each_process(tsk) {
		struct signal_struct *sig;
		short adj;

		/*
		 * Search for suitable tasks at or above the floor adj.
		 * The protected tier (adj >= 100) naturally excludes the
		 * foreground app and kthreads; escalation to 0 is last resort.
		 * Although oom_score_adj can still be changed
		 * while this code runs, it doesn't really matter; we just need
		 * a snapshot of the task's adj.
		 */
		sig = tsk->signal;
		adj = READ_ONCE(sig->oom_score_adj);
		if (adj < min_adj_floor ||
		    sig->flags & (SIGNAL_GROUP_EXIT | SIGNAL_GROUP_COREDUMP) ||
		    (thread_group_empty(tsk) && tsk->flags & PF_EXITING))
			continue;

		/* Store the task in a linked-list bucket based on its adj */
		tsk->simple_lmk_next = task_bucket[adj];
		task_bucket[adj] = tsk;

		/* Track the min and max adjs to speed up the loop below */
		if (adj > max_adj)
			max_adj = adj;
		if (adj < min_adj)
			min_adj = adj;
	}

	/* Start searching for victims from the highest adj (least important) */
	for (i = max_adj; i >= min_adj; i--) {
		int old_vindex;

		tsk = task_bucket[i];
		if (!tsk)
			continue;

		/* Clear out this bucket for the next time reclaim is done */
		task_bucket[i] = NULL;

		/* Iterate through every task with this adj */
		old_vindex = *vindex;
		do {
			struct task_struct *vtsk;

			vtsk = find_lock_task_mm(tsk);
			if (!vtsk)
				continue;

			/* Store this potential victim away for later */
			victims[*vindex].tsk = vtsk;
			victims[*vindex].mm = vtsk->mm;
			victims[*vindex].size = get_total_mm_pages(vtsk->mm);
			victims[*vindex].cold_size = victims[*vindex].size;
			victims[*vindex].cold_streak = 0;
			victims[*vindex].adj = i;

			/* Count the number of pages that have been found */
			pages_found += victims[*vindex].size;

			/* Make sure there's space left in the victim array */
			if (++*vindex == MAX_VICTIMS)
				break;
		} while ((tsk = tsk->simple_lmk_next));

		/* Go to the next bucket if nothing was found */
		if (*vindex == old_vindex)
			continue;

		/* Stop when we are out of space or have enough pages found */
		if (*vindex == MAX_VICTIMS || pages_found >= target_pages) {
			/* Zero out any remaining buckets we didn't touch */
			if (i > min_adj)
				memset(&task_bucket[min_adj], 0,
				       (i - min_adj) * sizeof(*task_bucket));
			break;
		}
	}
	rcu_read_unlock();

	/*
	 * Aging samples, phase 2. The collection above ran under
	 * rcu_read_lock(), which on PREEMPT kernels is a
	 * preempt-disable section: a PTE sweep there stalls the whole
	 * CPU for its duration (visible as stutter on app launch and
	 * in recents, which is exactly when reclaim is struggling).
	 * Sample here instead, with no RCU held: every collected victim
	 * still holds its task lock from phase 1, so temporarily drop
	 * it per victim (task pinned with get_task_struct(), mm pinned
	 * with mmget_not_zero()) to take mmap_read_lock() and walk,
	 * then relock. Victims that exited meanwhile are marked dead
	 * (tsk == NULL) and compacted out in process_victims().
	 * cold_size defaults to total size for unsampled victims, i.e.
	 * the previous ordering for them.
	 *
	 * Direct-triggered passes skip sampling entirely: a thread is
	 * stalled in direct reclaim right now (app launch, image
	 * decode, recents), so ordering finesse must not delay the
	 * kill. Sampling only runs on kswapd-triggered passes, where
	 * latency is not on the critical path.
	 */
	{
		int sampled = 0;
		int vi;
		unsigned long sweep_budget = SLMK_SAMPLE_PASS_MAX_PAGES;

		for (vi = 0; vi < *vindex; vi++) {
			struct victim_info *victim = &victims[vi];
			struct task_struct *vtsk = victim->tsk;
			struct task_struct *relocked;
			unsigned long hot;

			if (direct || sampled >= SLMK_MAX_SAMPLES ||
			    !sweep_budget)
				break;
			if (!mmget_not_zero(victim->mm))
				continue;
			get_task_struct(vtsk);
			task_unlock(vtsk);
			hot = mm_hot_pages(victim->mm, victim->size, &sweep_budget);
			mmput(victim->mm);
			sampled++;
			relocked = find_lock_task_mm(vtsk);
			put_task_struct(vtsk);
			if (!relocked) {
				victim->tsk = NULL;
				victim->mm = NULL;
				victim->size = 0;
				victim->cold_size = 0;
				victim->cold_streak = 0;
				victim->adj = SHRT_MIN;
				continue;
			}
			victim->tsk = relocked;
			victim->mm = relocked->mm;
			victim->cold_size = victim->size > hot ?
				victim->size - hot : 0;
			victim->cold_streak = mm_age_update(relocked->mm,
				relocked->mm->start_code, hot, victim->size);
		}

		/* Strict adj order first, then cold size within a tier */
		sort(victims, *vindex, sizeof(*victims),
		     victim_cmp_adj_cold, victim_swap);
	}

	return pages_found;
}

static int process_victims(int vlen, unsigned long target_pages)
{
	unsigned long pages_found = 0;
	int i, nr_to_kill = 0;

	/*
	 * Calculate the number of tasks that need to be killed and quickly
	 * release the references to those that'll live. Victims marked
	 * dead while sampling (tsk == NULL) are compacted out.
	 */
	for (i = 0; i < vlen; i++) {
		struct victim_info victim = victims[i];
		struct task_struct *vtsk = victim.tsk;

		if (!vtsk)
			continue;

		/* The victim's mm lock is taken in find_victims; release it */
		if (pages_found >= target_pages) {
			task_unlock(vtsk);
		} else {
			victims[nr_to_kill++] = victim;
			pages_found += victim.size;
		}
	}

	return nr_to_kill;
}

static void set_task_rt_prio(struct task_struct *tsk, int priority)
{
	const struct sched_param rt_prio = {
		.sched_priority = priority
	};

	sched_setscheduler_nocheck(tsk, SCHED_RR, &rt_prio);
}

static int scan_and_kill(unsigned long target_pages, short min_adj_floor,
			 bool direct)
{
	int i, nr_to_kill, nr_found = 0;
	static bool empty_warned;

	/*
	 * Reset nr_victims so the reaper thread and simple_lmk_mm_freed() are
	 * aware that the victims array is no longer valid.
	 */
	write_lock(&mm_free_lock);
	nr_victims = 0;
	write_unlock(&mm_free_lock);

	/* Populate the victims array with tasks sorted by adj and then size */
	find_victims(&nr_found, target_pages, min_adj_floor, direct);
	if (unlikely(!nr_found)) {
		/*
		 * Print once per empty episode, not per scan: under
		 * sustained pressure with only protected processes left,
		 * scans keep running at the backoff cadence and a
		 * per-scan print is pure log spam. scan_and_kill() is
		 * only called from the reclaim thread, so a plain static
		 * flag is sufficient (reset on the next productive pass).
		 */
		if (!empty_warned) {
			pr_err_ratelimited("No processes available to kill!\n");
			empty_warned = true;
		}
		return 0;
	}
	empty_warned = false;

	/*
	 * Keep strict adj ordering: kill the prefix needed to cover the
	 * target. No cross-adj size substitution, so a large low-adj
	 * victim can't displace several small high-adj ones.
	 */
	nr_to_kill = process_victims(nr_found, target_pages);

	/*
	 * Store the final number of victims for simple_lmk_mm_freed() and the
	 * reaper thread, and indicate that reclaim is active.
	 */
	write_lock(&mm_free_lock);
	nr_victims = nr_to_kill;
	reclaim_active = true;
	write_unlock(&mm_free_lock);

	/* Kill the victims */
	for (i = 0; i < nr_to_kill; i++) {
		struct victim_info *victim = &victims[i];
		struct task_struct *t, *vtsk = victim->tsk;
		struct mm_struct *mm = victim->mm;

		pr_info("Killing %s with adj %d to free %lu KiB (cold %lu KiB, streak %lu)\n", vtsk->comm,
			vtsk->signal->oom_score_adj,
			victim->size << (PAGE_SHIFT - 10),
			victim->cold_size << (PAGE_SHIFT - 10),
			victim->cold_streak);

		/* Make the victim reap anonymous memory first in exit_mmap() */
		set_bit(MMF_OOM_VICTIM, &mm->flags);

		/* Accelerate the victim's death by forcing the kill signal */
		do_send_sig_info(SIGKILL, SEND_SIG_FORCED, vtsk, PIDTYPE_TGID);

		/*
		 * Mark the thread group dead so that other kernel code knows,
		 * and then elevate the thread group to SCHED_RR with minimum RT
		 * priority. The entire group needs to be elevated because
		 * there's no telling which threads have references to the mm as
		 * well as which thread will happen to put the final reference
		 * and release the mm's memory. If the mm is released from a
		 * thread with low scheduling priority then it may take a very
		 * long time for exit_mmap() to complete.
		 */
		rcu_read_lock();
		for_each_thread(vtsk, t)
			set_tsk_thread_flag(t, TIF_MEMDIE);
		for_each_thread(vtsk, t)
			set_task_rt_prio(t, 1);
		/*
		 * Signals can't wake frozen tasks; only a thaw operation
		 * can. Thaw every thread, not just the leader: frozen
		 * non-leader threads hold mm references, so a leader-only
		 * thaw leaves exit_mmap() incomplete -- every pass then
		 * hits the completion timeout and fires again (observed
		 * on device as repeated kill bursts during QS/recents
		 * transitions). Thawing the whole group lets the entire
		 * victim actually die and free its memory in one pass.
		 */
		for_each_thread(vtsk, t)
			__thaw_task(t);
		rcu_read_unlock();

		/* Allow the victim to run on any CPU. This won't schedule. */
		set_cpus_allowed_ptr(vtsk, cpu_all_mask);

		/* Store the number of anon pages to sort victims for reaping */
		victim->size = get_mm_counter(mm, MM_ANONPAGES);

		/* Finally release the victim's task lock acquired earlier */
		task_unlock(vtsk);
	}

	/*
	 * Sort the victims by descending order of anonymous pages so the reaper
	 * thread can prioritize reaping the victims with the most anonymous
	 * pages first. Then wake the reaper thread if it's asleep. The lock
	 * orders the needs_reap store before waitqueue_active().
	 */
	write_lock(&mm_free_lock);
	sort(victims, nr_to_kill, sizeof(*victims), victim_cmp, victim_swap);
	atomic_set(&needs_reap, 1);
	write_unlock(&mm_free_lock);
	if (waitqueue_active(&reaper_waitq))
		wake_up(&reaper_waitq);

	/* Wait until all the victims die or until the timeout is reached */
	if (!wait_for_completion_timeout(&reclaim_done, RECLAIM_EXPIRES))
		pr_info("Timeout hit waiting for victims to die, proceeding\n");

	/* Clean up for future reclaims but let the reaper thread keep going */
	write_lock(&mm_free_lock);
	reinit_completion(&reclaim_done);
	reclaim_active = false;
	nr_killed = (atomic_t)ATOMIC_INIT(0);
	write_unlock(&mm_free_lock);

	return nr_found;
}

static int simple_lmk_reclaim_thread(void *data)
{
	/* Use maximum RT priority */
	set_task_rt_prio(current, MAX_RT_PRIO - 1);
	set_freezable();

	while (1) {
		int order;
		bool direct, in_cooldown, critical;
		long avail;
		unsigned long total, target;
		short floor;

		wait_event_freezable(oom_waitq, atomic_read(&needs_reclaim));
		/* Clear before killing so triggers during the kill latch next pass */
		atomic_set(&needs_reclaim, 0);
		order = atomic_xchg(&hint_order, 0);
		direct = atomic_xchg(&hint_direct, 0);

		/* Single snapshot so gating, target and tier agree */
		avail = si_mem_available();
		total = totalram_pages;

		/* Stale trigger: victims from the last pass already recovered us */
		if (!mem_low(avail, total)) {
			suppressed_streak = 0;
			episode_kills = 0;
			swap_defer_streak = 0;
			continue;
		}

		/*
		 * Backoff after a pass that found no victims: under
		 * sustained pressure the hook re-latches needs_reclaim
		 * immediately, and without this the thread rescans every
		 * process every few milliseconds (CPU burn during
		 * transitions). Critical pressure bypasses the backoff.
		 */
		if (!mem_critical(avail, total) &&
		    time_before(jiffies, no_kill_until))
			continue;

		critical = mem_critical(avail, total);
		in_cooldown = CONFIG_ANDROID_SIMPLE_LMK_COOLDOWN_MSEC > 0 &&
			      last_kill_jiffies &&
			      time_before(jiffies,
					  last_kill_jiffies + RECLAIM_COOLDOWN);

		/*
		 * Cooldown only throttles kswapd-triggered order-0 passes:
		 * a high-order allocation failing means
		 * compaction/fragmentation pressure that file reclaim
		 * won't relieve by waiting, so it bypasses. Critically
		 * low memory bypasses too, so a true OOM is never delayed
		 * by the cooldown.
		 *
		 * Direct stalls bypass the cooldown entirely (effective
		 * value 0 on that path): the stalled thread is an app
		 * waiting on allocation (launch, recents), and holding
		 * the kill for up to RECLAIM_COOLDOWN is felt directly as
		 * micro-stutter. Background kswapd passes keep the full
		 * cooldown, which is what prevents back-to-back passes
		 * from walking down the adj ladder during bursts.
		 */
		if (!direct && in_cooldown && order == 0 && !critical &&
		    ++suppressed_streak < 3)
			continue;
		suppressed_streak = 0;

		target = kill_target(avail, total);
		floor = PROTECT_ADJ;

		/*
		 * Swap-aware deferral: if zram/swap still has room for the
		 * whole shortfall and we are not critical, let kswapd swap
		 * pages out instead of killing. Capped so a full swap, a
		 * swapin storm, or unswappable pressure still falls
		 * through to killing instead of livelocking. Direct
		 * reclaim stalls skip the deferral: the allocating thread
		 * is already stalled (app launch, recents), so swapping
		 * out first only extends its stall -- kill promptly.
		 */
		if (!critical && !direct && swap_defer_streak < SWAP_DEFER_MAX &&
		    get_nr_swap_pages() > target) {
			swap_defer_streak++;
			continue;
		}
		swap_defer_streak = 0;

		/*
		 * Escalate below PROTECT_ADJ only when truly critical,
		 * and even then never below 100: foreground/visible
		 * processes (adj < 100) are off-limits to SLMK. Device
		 * evidence (mm-stress run 2) showed floor 0 cascading
		 * through adj 100/50 down to adj 0, killing the
		 * foreground app, Termux and the stressor itself while
		 * the pressure was still survivable by reclaim. If the
		 * system truly runs out, the kernel OOM killer remains
		 * the backstop and picks by oom_score, not by ladder.
		 */
		if (critical) {
			pr_info_ratelimited("escalating below adj %d (critical=%d order=%d streak=%d)\n",
					    PROTECT_ADJ, critical, order,
					    episode_kills);
			floor = 100;
		}

		if (scan_and_kill(target, floor, direct)) {
			last_kill_jiffies = jiffies;
			episode_kills++;
			no_kill_streak = 0;
		} else {
			/*
			 * Exponential backoff for consecutive empty scans:
			 * 100, 200, 400, 800 ms (capped). Under sustained
			 * pressure with only protected processes left, this
			 * keeps rescans (and the ratelimited log line) at
			 * most ~1/sec instead of every 100 ms forever.
			 */
			unsigned long backoff_ms = SLMK_NO_KILL_BACKOFF_MSEC <<
				min(no_kill_streak, 3);

			no_kill_until = jiffies + msecs_to_jiffies(backoff_ms);
			if (no_kill_streak < 10)
				no_kill_streak++;
		}
	}

	return 0;
}

static struct mm_struct *next_reap_victim(void)
{
	struct mm_struct *mm = NULL;
	bool should_retry = false;
	int i;

	/* Take a write lock so no victim's mm can be freed while scanning */
	write_lock(&mm_free_lock);
	for (i = 0; i < nr_victims; i++, mm = NULL) {
		/* Check if this victim is alive and hasn't been reaped yet */
		mm = victims[i].mm;
		if (!mm || test_bit(MMF_OOM_SKIP, &mm->flags))
			continue;

		/* Do a trylock so the reaper thread doesn't sleep */
		if (!down_read_trylock(&mm->mmap_sem)) {
			should_retry = true;
			continue;
		}

		/*
		 * Check MMF_OOM_SKIP again under the lock in case this mm was
		 * reaped by exit_mmap() and then had its page tables destroyed.
		 * No mmgrab() is needed because the reclaim thread sets
		 * MMF_OOM_VICTIM under task_lock() for the mm's task, which
		 * guarantees that MMF_OOM_VICTIM is always set before the
		 * victim mm can enter exit_mmap(). Therefore, an mmap read lock
		 * is sufficient to keep the mm struct itself from being freed.
		 */
		if (!test_bit(MMF_OOM_SKIP, &mm->flags))
			break;
		up_read(&mm->mmap_sem);
	}

	if (!mm) {
		if (should_retry)
			/* Return ERR_PTR(-EAGAIN) to try reaping again later */
			mm = ERR_PTR(-EAGAIN);
		else if (!reclaim_active)
			/*
			 * Nothing left to reap, so stop simple_lmk_mm_freed()
			 * from iterating over the victims array since reclaim
			 * is no longer active. Return NULL to stop reaping.
			 */
			nr_victims = 0;
	}
	write_unlock(&mm_free_lock);

	return mm;
}

static void reap_victims(void)
{
	struct mm_struct *mm;

	while ((mm = next_reap_victim())) {
		if (IS_ERR(mm)) {
			/* Wait one jiffy before trying to reap again */
			schedule_timeout_uninterruptible(1);
			continue;
		}

		/*
		 * Try to reap the victim. Unflag the mm for exit_mmap() reaping
		 * and mark it as reaped with MMF_OOM_SKIP if successful.
		 */
		if (__oom_reap_task_mm(mm)) {
			clear_bit(MMF_OOM_VICTIM, &mm->flags);
			set_bit(MMF_OOM_SKIP, &mm->flags);
		}
		up_read(&mm->mmap_sem);
	}
}

static int simple_lmk_reaper_thread(void *data)
{
	/* Use a lower priority than the reclaim thread */
	set_task_rt_prio(current, MAX_RT_PRIO - 2);
	set_freezable();

	while (1) {
		wait_event_freezable(reaper_waitq,
				     atomic_cmpxchg_relaxed(&needs_reap, 1, 0));
		reap_victims();
	}

	return 0;
}

void simple_lmk_mm_freed(struct mm_struct *mm)
{
	int i;

	mm_age_remove(mm);

	/*
	 * Victims are guaranteed to have MMF_OOM_SKIP set after exit_mmap()
	 * finishes. Use this to ignore unrelated dying processes.
	 */
	if (!test_bit(MMF_OOM_SKIP, &mm->flags))
		return;

	read_lock(&mm_free_lock);
	for (i = 0; i < nr_victims; i++) {
		if (victims[i].mm == mm) {
			/*
			 * Clear out this victim from the victims array and only
			 * increment nr_killed if reclaim is active. If reclaim
			 * isn't active, then clearing out the victim is done
			 * solely for the reaper thread to avoid freed victims.
			 */
			victims[i].mm = NULL;
			if (reclaim_active &&
			    atomic_inc_return_relaxed(&nr_killed) == nr_victims)
				complete(&reclaim_done);
			break;
		}
	}
	read_unlock(&mm_free_lock);
}

void simple_lmk_reclaim_needed(int order, bool direct)
{
	int cur;

	atomic_set(&needs_reclaim, 1);
	/* Latch the largest order seen; high-order bypasses the cooldown */
	cur = atomic_read(&hint_order);
	while (order > cur) {
		if (atomic_cmpxchg(&hint_order, cur, order) == cur)
			break;
		cur = atomic_read(&hint_order);
	}
	if (direct)
		atomic_set(&hint_direct, 1);
	smp_mb__after_atomic();
	if (waitqueue_active(&oom_waitq))
		wake_up(&oom_waitq);
}
EXPORT_SYMBOL_GPL(simple_lmk_reclaim_needed);

/* Start the reclaim and reaper threads exactly once, whether triggered
 * by an lmkd minfree write or by the built-in late init below. */
static int simple_lmk_start_threads(void)
{
	struct task_struct *thread;

	if (atomic_cmpxchg(&init_done, 0, 1))
		return 0;

	thread = kthread_run(simple_lmk_reaper_thread, NULL,
			     "simple_lmkd_reaper");
	BUG_ON(IS_ERR(thread));
	thread = kthread_run(simple_lmk_reclaim_thread, NULL,
			     "simple_lmkd");
	BUG_ON(IS_ERR(thread));

	return 0;
}

/* Initialize Simple LMK when lmkd in Android writes to the minfree parameter */
static int simple_lmk_init_set(const char *val, const struct kernel_param *kp)
{
	return simple_lmk_start_threads();
}

/*
 * Systems without a userspace lmkd never write minfree, which would
 * leave SLMK dormant forever. Start it with Kconfig defaults instead.
 */
static int __init simple_lmk_late_init(void)
{
	return simple_lmk_start_threads();
}
late_initcall(simple_lmk_late_init);

static const struct kernel_param_ops simple_lmk_init_ops = {
	.set = simple_lmk_init_set
};

/* Needed to prevent Android from thinking there's no LMK and thus rebooting */
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "lowmemorykiller."
module_param_cb(minfree, &simple_lmk_init_ops, NULL, 0200);
