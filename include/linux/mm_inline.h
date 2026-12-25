/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LINUX_MM_INLINE_H
#define LINUX_MM_INLINE_H

#include <linux/huge_mm.h>
#include <linux/swap.h>
#include <linux/page_idle.h>
#include <linux/folio_compat.h>

/**
 * page_is_file_cache - should the page be on a file LRU or anon LRU?
 * @page: the page to test
 *
 * Returns 1 if @page is page cache page backed by a regular filesystem,
 * or 0 if @page is anonymous, tmpfs or otherwise ram or swap backed.
 * Used by functions that manipulate the LRU lists, to sort a page
 * onto the right LRU list.
 *
 * We would like to get this info without a page flag, but the state
 * needs to survive until the page is last deleted from the LRU, which
 * could be as far down as __page_cache_release.
 */
static inline int page_is_file_cache(struct page *page)
{
	return !PageSwapBacked(page);
}

/**
 * page_flags_is_file_cache - should the page be on a file LRU or anon LRU?
 * @flags: the page flags to test
 *
 * Just like page_is_file_cache() but takes the page flags directly instead.
 */
static inline int page_flags_is_file_cache(const unsigned long *flags)
{
	return !test_bit(PG_swapbacked, flags);
}

static __always_inline void __update_lru_size(struct lruvec *lruvec,
				enum lru_list lru, enum zone_type zid,
				int nr_pages)
{
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	lockdep_assert_held(&pgdat->lru_lock);

	__mod_node_page_state(pgdat, NR_LRU_BASE + lru, nr_pages);
	__mod_zone_page_state(&pgdat->node_zones[zid],
				NR_ZONE_LRU_BASE + lru, nr_pages);
}

/*
 * __update_lru_size() for callers that don't hold lru_lock, so can't rely
 * on it disabling IRQs.
 */
static __always_inline void __update_lru_size_lockless(struct lruvec *lruvec,
						       enum lru_list lru,
						       enum zone_type zid,
						       long nr_pages)
{
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	WARN_ON_ONCE(nr_pages != (int)nr_pages);

	mod_lruvec_state(lruvec, NR_LRU_BASE + lru, nr_pages);
	mod_zone_page_state(&pgdat->node_zones[zid],
			    NR_ZONE_LRU_BASE + lru, nr_pages);
}

static __always_inline void update_lru_size(struct lruvec *lruvec,
				enum lru_list lru, enum zone_type zid,
				int nr_pages)
{
	__update_lru_size(lruvec, lru, zid, nr_pages);
#ifdef CONFIG_MEMCG
	mem_cgroup_update_lru_size(lruvec, lru, zid, nr_pages);
#endif
}

/**
 * __clear_page_lru_flags - clear page lru flags before releasing a page
 * @page: the page that was on lru and now has a zero reference
 */
static __always_inline void __clear_page_lru_flags(struct page *page)
{
	VM_BUG_ON_PAGE(!PageLRU(page), page);

	__ClearPageLRU(page);

	/* this shouldn't happen, so leave the flags to bad_page() */
	if (PageActive(page) && PageUnevictable(page))
		return;

	__ClearPageActive(page);
	__ClearPageUnevictable(page);
}

/**
 * page_lru - which LRU list should a page be on?
 * @page: the page to test
 *
 * Returns the LRU list a page should be on, as an index
 * into the array of LRU lists.
 */
static __always_inline enum lru_list page_lru(struct page *page)
{
	enum lru_list lru;

	VM_BUG_ON_PAGE(PageActive(page) && PageUnevictable(page), page);

	if (PageUnevictable(page))
		return LRU_UNEVICTABLE;

	lru = page_is_file_cache(page) ? LRU_INACTIVE_FILE : LRU_INACTIVE_ANON;
	if (PageActive(page))
		lru += LRU_ACTIVE;

	return lru;
}

#define lru_to_page(head) (list_entry((head)->prev, struct page, lru))

#ifdef CONFIG_LRU_GEN

#ifdef CONFIG_LRU_GEN_ENABLED
static inline bool lru_gen_enabled(void)
{
	DECLARE_STATIC_KEY_TRUE(lru_gen_caps[NR_LRU_GEN_CAPS]);

	return static_branch_likely(&lru_gen_caps[LRU_GEN_CORE]);
}
#else
static inline bool lru_gen_enabled(void)
{
	DECLARE_STATIC_KEY_FALSE(lru_gen_caps[NR_LRU_GEN_CAPS]);

	return static_branch_unlikely(&lru_gen_caps[LRU_GEN_CORE]);
}
#endif

static inline bool lru_gen_switching(void)
{
	DECLARE_STATIC_KEY_FALSE(lru_switch);

	return static_branch_unlikely(&lru_switch);
}

static inline bool lru_gen_in_fault(void)
{
	return current->in_lru_fault;
}

static inline int lru_gen_from_seq(unsigned long seq)
{
	return seq % MAX_NR_GENS;
}

static inline int lru_hist_from_seq(unsigned long seq)
{
	return seq % NR_HIST_GENS;
}

static inline int lru_get_gen_flags(unsigned long flags)
{
	int gen = (int)((flags & LRU_GEN_MASK) >> LRU_GEN_PGOFF);

	/* The gen is stored offset by one, so zero means off-list */
	VM_WARN_ON_ONCE(gen > MAX_NR_GENS);
	return gen - 1;
}

static inline int lru_tier_from_refs(unsigned int refs)
{
	/* The refs range must map into the tier index space. */
	BUILD_BUG_ON(BIT(LRU_TIER_MAX) < LRU_REFS_MAX);
	VM_WARN_ON_ONCE(refs > LRU_REFS_MAX);
	if (refs < LRU_REFS_WORKINGSET)
		return 0;
	return fls(refs - 1);
}

/**
 * lru_set_refs_flags() - set the LRU referenced count in a flags word
 * @flags: pointer to the page flags
 * @refs: referenced / access count number, between 0 and LRU_REFS_MAX,
 * inclusive.
 *
 * PG_referenced and PG_workingset are used as the lower two bits of the
 * refs counter, and the extra bits hold the remaining higher bits.
 * refs == 0 means both flags and the extra bits are all unset.
 * refs == 1 / 2 / 3 means PG_referenced and PG_workingset encode the
 * low two bits in binary order.
 */
static inline void lru_set_refs_flags(unsigned long *flags, unsigned int refs)
{
	VM_WARN_ON_ONCE(refs > LRU_REFS_MAX);
	BUILD_BUG_ON(LRU_REFS_MASK & (BIT(PG_referenced) | BIT(PG_workingset)));

	*flags &= ~LRU_REFS_FLAGS;
	if (refs & BIT(0))
		*flags |= BIT(PG_referenced);
	if (refs & BIT(1))
		*flags |= BIT(PG_workingset);
	if (LRU_REFS_WIDTH)
		*flags |= ((unsigned long)refs >> 2) << LRU_REFS_PGOFF;
}

/**
 * lru_get_refs_flags() - read the LRU referenced count from a flags word
 * @flags: the page flags
 *
 * Reads the LRU referenced count set by lru_set_refs_flags().
 */
static inline unsigned int lru_get_refs_flags(unsigned long flags)
{
	unsigned int refs;

	/* Decode the per-page reference state. */
	refs = !!(flags & BIT(PG_referenced));
	refs |= !!(flags & BIT(PG_workingset)) << 1;
	refs |= ((flags & LRU_REFS_MASK) >> LRU_REFS_PGOFF) << 2;
	return refs;
}

static inline unsigned int page_lru_refs(const struct page *page)
{
	return lru_get_refs_flags(READ_ONCE(page->flags));
}

/*
 * Referenced at least twice. Unlike lru_refs_is_active() this is not
 * bounds-checked: page_inc_lru_refs() evaluates refs unclamped.
 */
static inline bool lru_refs_is_workingset(unsigned int refs)
{
	return refs >= LRU_REFS_WORKINGSET;
}

static inline void page_set_lru_refs(struct page *page, unsigned int refs)
{
	unsigned long new_flags, old_flags;

	do {
		old_flags = READ_ONCE(page->flags);
		new_flags = old_flags;
		lru_set_refs_flags(&new_flags, refs);
		if (new_flags == old_flags)
			break;
	} while (cmpxchg(&page->flags, old_flags, new_flags) != old_flags);
}

void page_inc_lru_refs(struct page *page, unsigned int flags);

static inline int page_lru_gen(struct page *page)
{
	unsigned long flags = READ_ONCE(page->flags);

	return ((flags & LRU_GEN_MASK) >> LRU_GEN_PGOFF) - 1;
}


static inline void lru_set_gen_flags(unsigned long *flags, int gen)
{
	*flags &= ~LRU_GEN_MASK;
	*flags |= (gen + 1UL) << LRU_GEN_PGOFF;
}

static inline bool lru_gen_is_old(struct lruvec *lruvec, int type, int gen)
{
	unsigned long min_seq = READ_ONCE(lruvec->lrugen.min_seq[type]);

	/* The MIN_NR_GENS oldest generations, which eviction scans next */
	BUILD_BUG_ON(MIN_NR_GENS != 2);
	return gen == lru_gen_from_seq(min_seq) ||
	       gen == lru_gen_from_seq(min_seq + 1);
}

static inline bool lru_gen_is_active(struct lruvec *lruvec, int gen)
{
	unsigned long max_seq = READ_ONCE(lruvec->lrugen.max_seq);

	VM_WARN_ON_ONCE(gen >= MAX_NR_GENS);

	/* see the comment on MIN_NR_GENS */
	return gen == lru_gen_from_seq(max_seq) || gen == lru_gen_from_seq(max_seq - 1);
}

static inline void lru_gen_update_size(struct lruvec *lruvec, struct page *page,
				       int old_gen, int new_gen)
{
	int type = page_is_file_cache(page);
	int zone = page_zonenum(page);
	int delta = hpage_nr_pages(page);
	enum lru_list lru = type * LRU_INACTIVE_FILE;
	struct lru_gen_struct *lrugen = &lruvec->lrugen;

	VM_WARN_ON_ONCE(old_gen != -1 && old_gen >= MAX_NR_GENS);
	VM_WARN_ON_ONCE(new_gen != -1 && new_gen >= MAX_NR_GENS);
	VM_WARN_ON_ONCE(old_gen == -1 && new_gen == -1);

	if (old_gen >= 0)
		atomic_long_sub(delta, &lrugen->nr_pages[old_gen][type][zone]);
	if (new_gen >= 0)
		atomic_long_add(delta, &lrugen->nr_pages[new_gen][type][zone]);

	/* return now if not a promotion */
	if (old_gen < 0 || new_gen < 0)
		return;

	/* promotion */
	if (!lru_gen_is_active(lruvec, old_gen) && lru_gen_is_active(lruvec, new_gen)) {
		__update_lru_size(lruvec, lru, zone, -delta);
		__update_lru_size(lruvec, lru + LRU_ACTIVE, zone, delta);
	}

	/* demotion requires isolation, e.g., lru_deactivate_fn() */
	VM_WARN_ON_ONCE(lru_gen_is_active(lruvec, old_gen) &&
			!lru_gen_is_active(lruvec, new_gen));
}

static inline unsigned long lru_gen_page_seq(struct lruvec *lruvec, struct page *page,
					     bool reclaiming)
{
	int age;
	int type = page_is_file_cache(page);
	struct lru_gen_struct *lrugen = &lruvec->lrugen;
	bool workingset = lru_refs_is_workingset(page_lru_refs(page));

	/*
	 * Accessed through page tables (promoted by
	 * page_inc_lru_refs_walk) or through file descriptors
	 * (promoted by page_inc_lru_refs): PG_active is set at
	 * isolation or refault; workingset pages (refs >=
	 * LRU_REFS_WORKINGSET) are placed in the newest
	 * MIN_NR_GENS generations.
	 */
	if (PageActive(page))
		age = MIN_NR_GENS - workingset;
	else if (reclaiming)
		age = MAX_NR_GENS;
	else if ((!page_is_file_cache(page) && !PageSwapCache(page)) ||
		 (PageReclaim(page) &&
		  (PageDirty(page) || PageWriteback(page))))
		age = MIN_NR_GENS;
	else
		age = MAX_NR_GENS - workingset;

	return max(READ_ONCE(lrugen->max_seq) - age + 1,
		   READ_ONCE(lrugen->min_seq[type]));
}

static inline bool lru_gen_add_page(struct lruvec *lruvec, struct page *page, bool reclaiming)
{
	unsigned long seq;
	unsigned long flags;
	int gen = page_lru_gen(page);
	int type = page_is_file_cache(page);
	int zone = page_zonenum(page);
	int delta = hpage_nr_pages(page);
	enum lru_list lru = type * LRU_INACTIVE_FILE;
	struct lru_gen_struct *lrugen = &lruvec->lrugen;

	BUILD_BUG_ON(BIT(LRU_GEN_WIDTH - 1) != MAX_NR_GENS);
	VM_WARN_ON_ONCE_PAGE(gen != -1, page);

	if (PageUnevictable(page) || !lrugen->enabled)
		return false;
	seq = lru_gen_page_seq(lruvec, page, reclaiming);

	gen = lru_gen_from_seq(seq);
	flags = (gen + 1UL) << LRU_GEN_PGOFF;
	/* see the comment on MIN_NR_GENS about PG_active */
	set_mask_bits(&page->flags, LRU_GEN_MASK | BIT(PG_active), flags);

	lru_gen_update_size(lruvec, page, -1, gen);
	if (lru_gen_is_active(lruvec, gen))
		lru += LRU_ACTIVE;
	__update_lru_size(lruvec, lru, zone, delta);

	/* for rotate_reclaimable_page() */
	if (reclaiming)
		list_add_tail(&page->lru, &lrugen->lists[gen][type][zone]);
	else
		list_add(&page->lru, &lrugen->lists[gen][type][zone]);

	return true;
}

static inline bool lru_gen_del_page(struct lruvec *lruvec, struct page *page, bool reclaiming)
{
	unsigned long flags;
	int gen = page_lru_gen(page);
	int zone = page_zonenum(page);
	int delta = hpage_nr_pages(page);
	enum lru_list lru = page_is_file_cache(page) * LRU_INACTIVE_FILE;

	if (gen < 0)
		return false;

	VM_WARN_ON_ONCE_PAGE(PageActive(page), page);
	VM_WARN_ON_ONCE_PAGE(PageUnevictable(page), page);

	/* for migrate_page_states() */
	flags = !reclaiming && lru_gen_is_active(lruvec, gen) ? BIT(PG_active) : 0;
	set_mask_bits(&page->flags, LRU_GEN_MASK, flags);

	lru_gen_update_size(lruvec, page, gen, -1);
	if (lru_gen_is_active(lruvec, gen))
		lru += LRU_ACTIVE;
	__update_lru_size(lruvec, lru, zone, -delta);
	list_del(&page->lru);

	return true;
}

/**
 * page_migrate_lru_refs - copy the reference state to a new page
 * @new: the destination page
 * @old: the source page
 *
 * Transfer the reference state to @new during migration: the MGLRU
 * refs count, including PG_referenced, or just PG_referenced for the
 * active/inactive LRU. (Page-based counterpart of upstream
 * folio_migrate_lru_refs(); struct folio is the folio_compat page
 * overlay in this tree.)
 */
static inline void page_migrate_lru_refs(struct page *new, const struct page *old)
{
	page_set_lru_refs(new, page_lru_refs(old));
}

/**
 * page_test_workingset - Test if a page is in the workingset.
 * @page: the page
 *
 * A page is workingset when its LRU refs count reaches
 * LRU_REFS_WORKINGSET. Under the classical LRU flag encoding,
 * this is just testing the PG_workingset bit.
 *
 * Return: true if the page is workingset.
 */
static inline bool page_test_workingset(const struct page *page)
{
	return lru_refs_is_workingset(page_lru_refs(page));
}

#else

static inline bool lru_gen_enabled(void)
{
	return false;
}

static inline bool lru_gen_switching(void)
{
	return false;
}

static inline bool lru_gen_in_fault(void)
{
	return false;
}

static inline bool lru_gen_add_page(struct lruvec *lruvec, struct page *page, bool reclaiming)
{
	return false;
}

static inline bool lru_gen_del_page(struct lruvec *lruvec, struct page *page, bool reclaiming)
{
	return false;
}

static inline void page_inc_lru_refs(struct page *page, unsigned int flags)
{
	/* Should not be called with !CONFIG_LRU_GEN */
	WARN_ON_ONCE(1);
}

static inline void page_migrate_lru_refs(struct page *new, const struct page *old)
{
	if (test_bit(PG_referenced, &old->flags))
		SetPageReferenced(new);
	if (test_bit(PG_workingset, &old->flags))
		SetPageWorkingset(new);
}

static inline bool page_test_workingset(const struct page *page)
{
	return PageWorkingset(page);
}

#endif /* CONFIG_LRU_GEN */

/**
 * page_inc_lru_refs_fast - Bump page refs count without promotion.
 * @page: the page
 *
 * Raise refs from 0 to LRU_REFS_REFERENCED and leave hotter pages
 * untouched. For a page off the gen lists with MGLRU off, a plain
 * PG_referenced set. This replaces SetPageReferenced(), which corrupts
 * the MGLRU refs count, for paths that must stay cheap like GUP-fast: no
 * lruvec lookup, accounting or promotion. Use mark_page_accessed()
 * everywhere else.
 */
static inline void page_inc_lru_refs_fast(struct page *page)
{
	unsigned long new_flags, old_flags;

	do {
		old_flags = READ_ONCE(page->flags);
		if (old_flags & BIT(PG_referenced))
			break;
		if (lru_get_gen_flags(old_flags) >= 0 || lru_gen_enabled()) {
			if (old_flags & LRU_REFS_FLAGS)
				break;
		}
		new_flags = old_flags | BIT(PG_referenced);
	} while (cmpxchg(&page->flags, old_flags, new_flags) != old_flags);
}

/**
 * page_test_lru_refs - Test if an LRU managed page has been referenced.
 * @page: The page to test.
 *
 * Returns true if the MGLRU refs count is nonzero, or PG_referenced is set,
 * which is also correct for the non-MGLRU case, or if PG_young is set. Kept
 * as a separate helper, to avoid splattering the lru_gen_enabled() static
 * key.
 */
static inline bool page_test_lru_refs(struct page *page)
{
	if (page_is_young(page))
		return true;
#ifdef CONFIG_LRU_GEN
	if (lru_gen_enabled())
		return page_lru_refs(page) > 0;
#endif
	return PageReferenced(page);
}

/**
 * page_clear_lru_refs - Clear the referenced state of an LRU managed page.
 * @page: The page to clear.
 *
 * Reset the MGLRU refs count to zero, or clear PG_referenced, leaving
 * PG_workingset alone for the non-MGLRU case, and clear PG_young. Kept as
 * a separate helper just like page_test_lru_refs().
 */
static inline void page_clear_lru_refs(struct page *page)
{
	test_and_clear_page_young(page);
#ifdef CONFIG_LRU_GEN
	if (lru_gen_enabled())
		page_set_lru_refs(page, 0);
	else
#endif
		ClearPageReferenced(page);
}

static __always_inline void add_page_to_lru_list(struct page *page,
				struct lruvec *lruvec)
{
	enum lru_list lru = page_lru(page);

	if (lru_gen_add_page(lruvec, page, false))
		return;

	update_lru_size(lruvec, lru, page_zonenum(page), hpage_nr_pages(page));
	list_add(&page->lru, &lruvec->lists[lru]);
}

static __always_inline void add_page_to_lru_list_tail(struct page *page,
				struct lruvec *lruvec)
{
	enum lru_list lru = page_lru(page);

	if (lru_gen_add_page(lruvec, page, true))
		return;

	update_lru_size(lruvec, lru, page_zonenum(page), hpage_nr_pages(page));
	list_add_tail(&page->lru, &lruvec->lists[lru]);
}

static __always_inline void add_folio_to_lru_list(struct folio *folio,
					struct lruvec *lruvec)
{
	add_page_to_lru_list(folio_page(folio, 0), lruvec);
}

static __always_inline void add_folio_to_lru_list_tail(struct folio *folio,
					struct lruvec *lruvec)
{
	add_page_to_lru_list_tail(folio_page(folio, 0), lruvec);
}

static __always_inline void del_page_from_lru_list(struct page *page,
				struct lruvec *lruvec)
{
	if (lru_gen_del_page(lruvec, page, false))
		return;

	list_del(&page->lru);
	update_lru_size(lruvec, page_lru(page), page_zonenum(page),
			-hpage_nr_pages(page));
}

/*
 * Port of re-noroi 6630eb89e (Yu Zhao upstream): a VMA with VM_SEQ_READ
 * or VM_RAND_READ exhibits no temporal locality for LRU purposes.
 */
static inline bool vma_has_recency(struct vm_area_struct *vma)
{
	if (vma->vm_flags & (VM_SEQ_READ | VM_RAND_READ))
		return false;

	if (vma->vm_file && (vma->vm_file->f_mode & FMODE_NOREUSE))
		return false;

	return true;
}
#endif
