// SPDX-License-Identifier: GPL-2.0
/* User space multi-generational LRU core; see upager_mglru.h. */
#include "upager_mglru.h"

#include <stdlib.h>
#include <string.h>

enum { ST_FREE = 0, ST_RESIDENT = 1, ST_SELECTED = 2 };

struct entry {
	uint64_t cookie;
	uint64_t seq;
	int64_t pos;		/* ascending = scanned first; low = list tail */
	uint32_t nr_pages, cost;
	uint8_t type, field, referenced, ws, eligible, swapcache, state, tier;
};

/* Open addressing map cookie -> index, backward-shift deletion. */
struct hmap {
	uint64_t *key;
	int32_t *val;		/* -1 = empty */
	uint32_t mask;
};

struct shadow {
	uint64_t cookie, seq;
	uint8_t type, field, ws, valid;
};

struct upm_vec {
	struct upm_cfg cfg;
	uint64_t max_seq, min_seq[UPM_TYPES];
	int64_t head_ctr, tail_ctr;
	struct entry *e;
	int32_t *freelist;
	uint32_t nfree, tracked, nselected, large_folios;
	struct hmap map;
	struct shadow *sh;
	uint32_t sh_head;
	struct hmap shmap;
	uint64_t avg_refaulted[UPM_TYPES][UPM_TIERS];
	uint64_t avg_total[UPM_TYPES][UPM_TIERS];
	uint64_t protected_[UPM_HIST][UPM_TYPES][UPM_TIERS];
	uint64_t evicted[UPM_HIST][UPM_TYPES][UPM_TIERS];
	uint64_t refaulted[UPM_HIST][UPM_TYPES][UPM_TIERS];
	struct upm_stats st;
	struct entry **scratch;	/* capacity-sized, scan ordering */
};

/* ---------------------------------------------------------------- map */

static uint64_t mix(uint64_t x)
{
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

static int hmap_init(struct hmap *m, uint32_t n)
{
	uint32_t sz = 8;

	while (sz < n * 2)
		sz <<= 1;
	m->key = calloc(sz, sizeof(*m->key));
	m->val = malloc(sz * sizeof(*m->val));
	if (!m->key || !m->val)
		return -1;
	memset(m->val, 0xff, sz * sizeof(*m->val));
	m->mask = sz - 1;
	return 0;
}

static void hmap_free(struct hmap *m)
{
	free(m->key);
	free(m->val);
	memset(m, 0, sizeof(*m));
}

static int32_t hmap_get(const struct hmap *m, uint64_t key)
{
	uint32_t i = (uint32_t)mix(key) & m->mask;

	while (m->val[i] >= 0) {
		if (m->key[i] == key)
			return m->val[i];
		i = (i + 1) & m->mask;
	}
	return -1;
}

static void hmap_put(struct hmap *m, uint64_t key, int32_t val)
{
	uint32_t i = (uint32_t)mix(key) & m->mask;

	while (m->val[i] >= 0)
		i = (i + 1) & m->mask;
	m->key[i] = key;
	m->val[i] = val;
}

static void hmap_del(struct hmap *m, uint64_t key)
{
	uint32_t i = (uint32_t)mix(key) & m->mask, j;

	while (m->val[i] >= 0 && m->key[i] != key)
		i = (i + 1) & m->mask;
	if (m->val[i] < 0)
		return;
	m->val[i] = -1;
	j = i;
	for (;;) {
		uint32_t k;

		j = (j + 1) & m->mask;
		if (m->val[j] < 0)
			return;
		k = (uint32_t)mix(m->key[j]) & m->mask;
		/* move j into hole i unless its home k lies cyclically in (i, j] */
		if ((i <= j) ? (i < k && k <= j) : (i < k || k <= j))
			continue;
		m->key[i] = m->key[j];
		m->val[i] = m->val[j];
		m->val[j] = -1;
		i = j;
	}
}

/* ------------------------------------------------------------ helpers */

static uint32_t refs_of(const struct entry *e)
{
	return e->referenced ? (uint32_t)e->field + 1 : 0;
}

uint32_t upm_tier_of(uint32_t refs, bool ws)
{
	uint32_t t = 0;

	if (ws)
		return UPM_TIERS - 1;
	/* order_base_2(refs): 0,1 -> 0, 2 -> 1, 3,4 -> 2 */
	while ((1U << t) < refs)
		t++;
	return t;
}

static uint32_t hist_of(uint64_t seq)
{
	return (uint32_t)(seq % UPM_HIST);
}

static uint32_t nr_of(const struct entry *e)
{
	return e->nr_pages;
}

static uint64_t eff_seq(const struct upm_vec *v, const struct entry *e)
{
	/* a type whose min_seq was advanced past old pages (swappiness skip) */
	return e->seq < v->min_seq[e->type] ? v->min_seq[e->type] : e->seq;
}

static void head_insert(struct upm_vec *v, struct entry *e) { e->pos = ++v->head_ctr; }
static void tail_insert(struct upm_vec *v, struct entry *e) { e->pos = --v->tail_ctr; }

static uint32_t min_type(uint32_t sw) { return sw == 0; }
static uint32_t max_type(uint32_t sw) { return sw < UPM_SWAPPINESS_ANON_ONLY; }

static uint64_t evictable_min_seq(const struct upm_vec *v, uint32_t sw)
{
	uint64_t a = v->min_seq[min_type(sw)], b = v->min_seq[max_type(sw)];

	return a < b ? a : b;
}

/* lru_gen_folio_seq(reclaiming=false) with window in place of MAX_NR_GENS */
static uint64_t folio_seq(const struct upm_vec *v, const struct entry *e, bool active)
{
	uint32_t gen;
	uint64_t seq;

	if (active)
		gen = UPM_MIN_GENS - e->ws;
	else if (e->type == UPM_ANON && !e->swapcache)
		gen = UPM_MIN_GENS;
	else
		gen = v->cfg.window - e->ws;
	seq = v->max_seq + 1 - gen;
	return seq < v->min_seq[e->type] ? v->min_seq[e->type] : seq;
}

static uint64_t mul_sat(uint64_t a, uint64_t b)
{
	if (a && b > UINT64_MAX / a)
		return UINT64_MAX;
	return a * b;
}

/* -------------------------------------------------------- control pos */

void upm_read_ctrl_pos(const struct upm_vec *v, uint32_t type, uint32_t tier,
		       uint32_t gain, struct upm_ctrl_pos *pos)
{
	uint32_t i, last = tier < UPM_TIERS - 1 ? tier : UPM_TIERS - 1;
	uint32_t hist = hist_of(v->min_seq[type]);

	pos->gain = gain;
	pos->refaulted = pos->total = 0;
	for (i = tier % UPM_TIERS; i <= last; i++) {
		pos->refaulted += v->avg_refaulted[type][i] + v->refaulted[hist][type][i];
		pos->total += v->avg_total[type][i] + v->protected_[hist][type][i] +
			      v->evicted[hist][type][i];
	}
}

bool upm_positive_ctrl_err(const struct upm_ctrl_pos *sp, const struct upm_ctrl_pos *pv)
{
	uint64_t lhs, rhs;

	if (pv->refaulted < UPM_MIN_BATCH)
		return true;
	lhs = mul_sat(mul_sat(pv->refaulted, sp->total + UPM_MIN_BATCH), sp->gain);
	rhs = mul_sat(mul_sat(sp->refaulted + 1, pv->total), pv->gain);
	return lhs <= rhs;
}

uint32_t upm_get_tier_idx(const struct upm_vec *v, uint32_t type)
{
	struct upm_ctrl_pos sp, pv;
	uint32_t tier;

	upm_read_ctrl_pos(v, type, 0, 2, &sp);
	for (tier = 1; tier < UPM_TIERS; tier++) {
		upm_read_ctrl_pos(v, type, tier, 3, &pv);
		if (!upm_positive_ctrl_err(&sp, &pv))
			break;
	}
	return tier - 1;
}

uint32_t upm_get_type_to_scan(const struct upm_vec *v, uint32_t sw)
{
	struct upm_ctrl_pos sp, pv;

	if (sw <= UPM_MIN_SWAPPINESS + 1)
		return UPM_FILE;
	if (sw >= UPM_MAX_SWAPPINESS)
		return UPM_ANON;
	upm_read_ctrl_pos(v, UPM_ANON, UPM_TIERS, sw, &sp);
	upm_read_ctrl_pos(v, UPM_FILE, UPM_TIERS, UPM_MAX_SWAPPINESS - sw, &pv);
	return upm_positive_ctrl_err(&sp, &pv) ? UPM_FILE : UPM_ANON;
}

static void reset_ctrl_pos(struct upm_vec *v, uint32_t type, bool carryover)
{
	/* NR_HIST_GENS > 1: carryover averages, !carryover clears */
	uint64_t seq = carryover ? v->min_seq[type] : v->max_seq + 1;
	uint32_t hist = hist_of(seq), tier;

	for (tier = 0; tier < UPM_TIERS; tier++) {
		if (carryover) {
			v->avg_refaulted[type][tier] =
				(v->avg_refaulted[type][tier] + v->refaulted[hist][type][tier]) / 2;
			v->avg_total[type][tier] =
				(v->avg_total[type][tier] + v->protected_[hist][type][tier] +
				 v->evicted[hist][type][tier]) / 2;
		} else {
			v->refaulted[hist][type][tier] = 0;
			v->evicted[hist][type][tier] = 0;
			v->protected_[hist][type][tier] = 0;
		}
	}
}

/* ---------------------------------------------------------- lifecycle */

struct upm_vec *upm_create(const struct upm_cfg *cfg, int *err)
{
	struct upm_vec *v;
	uint32_t i;
	int rc = UPM_E_INVAL;

	if (!cfg || cfg->window < UPM_MIN_GENS || cfg->window > UPM_MAX_GENS ||
	    !cfg->capacity || cfg->capacity > UPM_MAX_CAPACITY ||
	    cfg->shadow_capacity > UPM_MAX_CAPACITY)
		goto fail;
	rc = UPM_E_NOMEM;
	v = calloc(1, sizeof(*v));
	if (!v)
		goto fail;
	v->cfg = *cfg;
	/* lru_gen_init_lruvec(): max_seq = MIN_NR_GENS + 1, i.e. a full window of 4 */
	v->max_seq = cfg->window - 1;
	v->min_seq[0] = v->min_seq[1] = 0;
	v->e = calloc(cfg->capacity, sizeof(*v->e));
	v->freelist = malloc(cfg->capacity * sizeof(*v->freelist));
	v->scratch = malloc(cfg->capacity * sizeof(*v->scratch));
	if (!v->e || !v->freelist || !v->scratch || hmap_init(&v->map, cfg->capacity))
		goto free;
	if (cfg->shadow_capacity) {
		v->sh = calloc(cfg->shadow_capacity, sizeof(*v->sh));
		if (!v->sh || hmap_init(&v->shmap, cfg->shadow_capacity))
			goto free;
	}
	for (i = 0; i < cfg->capacity; i++)
		v->freelist[i] = (int32_t)(cfg->capacity - 1 - i);
	v->nfree = cfg->capacity;
	if (err)
		*err = UPM_OK;
	return v;
free:
	upm_destroy(v);
fail:
	if (err)
		*err = rc;
	return NULL;
}

void upm_destroy(struct upm_vec *v)
{
	if (!v)
		return;
	free(v->e);
	free(v->freelist);
	free(v->scratch);
	free(v->sh);
	hmap_free(&v->map);
	hmap_free(&v->shmap);
	free(v);
}

static void copy_map(struct hmap *dst, const struct hmap *src)
{
	size_t size = src->mask + 1;

	memcpy(dst->key, src->key, size * sizeof(*src->key));
	memcpy(dst->val, src->val, size * sizeof(*src->val));
}

static struct upm_vec *clone_vec(const struct upm_vec *src)
{
	struct upm_vec *dst = upm_create(&src->cfg, NULL);
	struct upm_vec state = *src;

	if (!dst)
		return NULL;
	/* Keep every allocation private. Scratch pointers are transient and
	 * must never refer into the original vector.
	 */
	state.e = dst->e;
	state.freelist = dst->freelist;
	state.map = dst->map;
	state.sh = dst->sh;
	state.shmap = dst->shmap;
	state.scratch = dst->scratch;
	*dst = state;
	memcpy(dst->e, src->e, src->cfg.capacity * sizeof(*src->e));
	memcpy(dst->freelist, src->freelist, src->cfg.capacity * sizeof(*src->freelist));
	copy_map(&dst->map, &src->map);
	if (src->sh) {
		memcpy(dst->sh, src->sh, src->cfg.shadow_capacity * sizeof(*src->sh));
		copy_map(&dst->shmap, &src->shmap);
	}
	return dst;
}

/* ------------------------------------------------------------- input */

static int fail(struct upm_vec *v, int rc)
{
	switch (rc) {
	case UPM_E_DUP: v->st.err_dup++; break;
	case UPM_E_FULL: v->st.err_full++; break;
	case UPM_E_NOENT: v->st.err_noent++; break;
	case UPM_E_STATE: v->st.err_state++; break;
	default: v->st.err_inval++; break;
	}
	return rc;
}

static void free_entry(struct upm_vec *v, struct entry *e)
{
	hmap_del(&v->map, e->cookie);
	if (e->state == ST_SELECTED)
		v->nselected--;
	if (e->nr_pages > 1)
		v->large_folios--;
	v->tracked--;
	e->state = ST_FREE;
	v->freelist[v->nfree++] = (int32_t)(e - v->e);
}

static void shadow_forget(struct upm_vec *v, uint64_t cookie)
{
	int32_t i;

	if (!v->sh)
		return;
	i = hmap_get(&v->shmap, cookie);
	if (i >= 0) {
		hmap_del(&v->shmap, cookie);
		v->sh[i].valid = 0;
	}
}

static void shadow_put(struct upm_vec *v, const struct entry *e)
{
	struct shadow *s;

	if (!v->sh)
		return;
	shadow_forget(v, e->cookie);
	s = &v->sh[v->sh_head];
	if (s->valid) {
		hmap_del(&v->shmap, s->cookie);
		v->st.shadow_dropped++;
	}
	s->cookie = e->cookie;
	s->seq = v->min_seq[e->type];
	s->type = e->type;
	s->field = refs_of(e) > 1 ? (uint8_t)(refs_of(e) - 1) : 0;	/* max(refs-1, 0) */
	s->ws = e->ws;
	s->valid = 1;
	hmap_put(&v->shmap, e->cookie, (int32_t)v->sh_head);
	v->sh_head = (v->sh_head + 1) % v->cfg.shadow_capacity;
}

/* lru_gen_refault(): consume the shadow, return true when counted */
static bool shadow_refault(struct upm_vec *v, struct entry *e)
{
	struct shadow *s;
	int32_t i;
	uint64_t d;
	uint32_t refs, tier;

	if (!v->sh)
		return false;
	i = hmap_get(&v->shmap, e->cookie);
	if (i < 0)
		return false;
	s = &v->sh[i];
	hmap_del(&v->shmap, e->cookie);
	s->valid = 0;
	v->st.refault_hits++;
	if (s->type != e->type)
		return false;
	d = v->max_seq > s->seq ? v->max_seq - s->seq : s->seq - v->max_seq;
	if (d >= v->cfg.window) {	/* !recent */
		v->st.refault_stale++;
		return false;
	}
	refs = (uint32_t)s->field + 1;
	tier = upm_tier_of(refs, s->ws);
	v->refaulted[hist_of(v->min_seq[e->type])][e->type][tier] += nr_of(e);
	v->st.refault_recent++;
	if (s->ws)
		e->ws = 1;
	return true;
}

int upm_add(struct upm_vec *v, const struct upm_page *p)
{
	struct entry *e;
	int32_t idx;

	if (!v || !p || p->type >= UPM_TYPES || p->refs > UPM_REFS_MAX ||
	    (p->flags & ~UPM_F_ALL))
		return v ? fail(v, UPM_E_INVAL) : UPM_E_INVAL;
	if (p->nr_pages > UPM_MAX_CAPACITY)
		return fail(v, UPM_E_INVAL);
	if (hmap_get(&v->map, p->cookie) >= 0)
		return fail(v, UPM_E_DUP);
	if (!v->nfree)
		return fail(v, UPM_E_FULL);
	idx = v->freelist[--v->nfree];
	e = &v->e[idx];
	memset(e, 0, sizeof(*e));
	e->cookie = p->cookie;
	e->type = (uint8_t)p->type;
	e->nr_pages = p->nr_pages ? p->nr_pages : 1;
	e->referenced = p->refs > 0;
	e->field = p->refs > 0 ? (uint8_t)(p->refs - 1) : 0;
	e->ws = !!(p->flags & UPM_F_WORKINGSET);
	e->eligible = !!(p->flags & UPM_F_ELIGIBLE);
	e->swapcache = !!(p->flags & UPM_F_SWAPCACHE);
	e->state = ST_RESIDENT;
	if (p->flags & UPM_F_REFAULT)
		shadow_refault(v, e);
	e->seq = folio_seq(v, e, !!(p->flags & UPM_F_ACTIVE));
	e->tier = (uint8_t)upm_tier_of(refs_of(e), e->ws);
	head_insert(v, e);
	hmap_put(&v->map, e->cookie, idx);
	v->tracked++;
	if (e->nr_pages > 1)
		v->large_folios++;
	v->st.added++;
	return UPM_OK;
}

static void inc_refs(struct entry *e)	/* lru_gen_inc_refs() */
{
	if (!e->referenced) {
		e->referenced = 1;
		e->field = 0;
		return;
	}
	if (e->field == UPM_REFS_MAX - 1) {
		e->ws = 1;
		return;
	}
	e->field++;
}

int upm_observe(struct upm_vec *v, const struct upm_obs *o)
{
	struct entry *e;
	int32_t i;
	uint32_t n;

	if (!v || !o || o->type >= UPM_TYPES)
		return v ? fail(v, UPM_E_INVAL) : UPM_E_INVAL;
	i = hmap_get(&v->map, o->cookie);
	if (i < 0)
		return fail(v, UPM_E_NOENT);
	e = &v->e[i];
	if (e->type != o->type)
		return fail(v, UPM_E_INVAL);
	if (e->state != ST_RESIDENT)	/* isolated: lru_gen_del_folio() already ran */
		return fail(v, UPM_E_STATE);
	e->eligible = o->eligible;
	for (n = 0; n < o->fd_accesses && n < 8; n++)
		inc_refs(e);
	if (o->young) {	/* folio_update_gen(max_seq) */
		if (!e->referenced && !e->ws) {
			e->referenced = 1;
			e->field = 0;
			v->st.young_referenced++;
		} else {
			e->referenced = 0;
			e->field = 0;
			e->ws = 1;
			if (e->seq != v->max_seq) {
				e->seq = v->max_seq;
				head_insert(v, e);
			}
			v->st.young_promoted++;
		}
	}
	e->tier = (uint8_t)upm_tier_of(refs_of(e), e->ws);
	v->st.observed++;
	return UPM_OK;
}

int upm_set_cost(struct upm_vec *v, uint64_t cookie, uint32_t cost)
{
	int32_t i;

	if (!v)
		return UPM_E_INVAL;
	i = hmap_get(&v->map, cookie);
	if (i < 0)
		return fail(v, UPM_E_NOENT);
	if (v->e[i].state != ST_RESIDENT)
		return fail(v, UPM_E_STATE);
	v->e[i].cost = cost;
	return UPM_OK;
}

int upm_invalidate(struct upm_vec *v, uint64_t cookie)
{
	int32_t i;

	if (!v)
		return UPM_E_INVAL;
	i = hmap_get(&v->map, cookie);
	if (i < 0)
		return fail(v, UPM_E_NOENT);
	free_entry(v, &v->e[i]);
	v->st.invalidated++;
	return UPM_OK;
}

/* ------------------------------------------------------------- aging */

uint32_t upm_nr_gens(const struct upm_vec *v, uint32_t type)
{
	return (uint32_t)(v->max_seq - v->min_seq[type] + 1);
}

uint64_t upm_gen_pages(const struct upm_vec *v, uint32_t type, uint64_t seq)
{
	uint64_t n = 0;
	uint32_t i;

	for (i = 0; i < v->cfg.capacity; i++) {
		const struct entry *e = &v->e[i];

		if (e->state == ST_RESIDENT && e->type == type && eff_seq(v, e) == seq)
			n += e->nr_pages;
	}
	return n;
}

bool upm_should_age(const struct upm_vec *v, uint32_t sw, uint64_t *nr_to_scan)
{
	uint64_t size = 0, seq;
	uint32_t t;

	if (nr_to_scan)
		*nr_to_scan = 0;
	if (evictable_min_seq(v, sw) + UPM_MIN_GENS > v->max_seq)
		return true;
	for (t = min_type(sw); t <= max_type(sw); t++)
		for (seq = v->min_seq[t]; seq <= v->max_seq; seq++)
			size += upm_gen_pages(v, t, seq);
	if (nr_to_scan)
		*nr_to_scan = size;
	return evictable_min_seq(v, sw) + UPM_MIN_GENS == v->max_seq;
}

/* folio_inc_gen(): next gen of the oldest, refs cleared, workingset kept */
static void inc_gen(struct upm_vec *v, struct entry *e)
{
	e->seq = v->min_seq[e->type] + 1;
	e->referenced = 0;
	e->field = 0;
	e->tier = (uint8_t)upm_tier_of(0, e->ws);
}

static void count_protected(struct upm_vec *v, const struct entry *e, uint32_t hist, uint32_t tier)
{
	/* don't count the workingset being lazily promoted */
	if (refs_of(e) + e->ws != UPM_REFS_MAX + 1)
		v->protected_[hist][e->type][tier] += e->nr_pages;
}

static void inc_min_seq(struct upm_vec *v, uint32_t type, uint32_t sw)
{
	uint64_t old = v->min_seq[type];
	uint32_t hist = hist_of(old), i;
	uint32_t n = 0, k;

	if ((type == UPM_FILE && sw == UPM_SWAPPINESS_ANON_ONLY) ||
	    (type == UPM_ANON && !sw))
		goto done;
	for (i = 0; i < v->cfg.capacity; i++) {
		struct entry *e = &v->e[i];

		if (e->state == ST_RESIDENT && e->type == type && eff_seq(v, e) == old)
			v->scratch[n++] = e;
	}
	/* oldest first = lowest pos first, as walking the list from its tail */
	for (i = 1; i < n; i++) {	/* insertion order is by index; sort by pos */
		struct entry *x = v->scratch[i];

		for (k = i; k > 0 && v->scratch[k - 1]->pos > x->pos; k--)
			v->scratch[k] = v->scratch[k - 1];
		v->scratch[k] = x;
	}
	for (i = 0; i < n; i++) {
		struct entry *e = v->scratch[i];
		uint32_t tier = upm_tier_of(refs_of(e), e->ws);

		count_protected(v, e, hist, tier);
		inc_gen(v, e);
		tail_insert(v, e);
	}
done:
	reset_ctrl_pos(v, type, true);
	v->min_seq[type]++;
	v->st.min_seq_incs++;
}

int upm_age(struct upm_vec *v, uint32_t sw)
{
	uint32_t type;

	if (!v || sw > UPM_SWAPPINESS_ANON_ONLY)
		return v ? fail(v, UPM_E_INVAL) : UPM_E_INVAL;
	for (type = 0; type < UPM_TYPES; type++)
		if (upm_nr_gens(v, type) >= v->cfg.window)
			inc_min_seq(v, type, sw);
	for (type = 0; type < UPM_TYPES; type++)
		reset_ctrl_pos(v, type, false);
	v->max_seq++;
	v->st.aged++;
	return UPM_OK;
}

/* try_to_inc_min_seq() */
static bool try_inc_min_seq(struct upm_vec *v, uint32_t sw)
{
	uint64_t ms[UPM_TYPES] = { v->min_seq[0], v->min_seq[1] };
	bool inc = false, success = false;
	uint32_t t;

	for (t = min_type(sw); t <= max_type(sw); t++)
		while (ms[t] + UPM_MIN_GENS <= v->max_seq) {
			if (upm_gen_pages(v, t, ms[t]))
				break;
			ms[t]++;
			inc = true;
		}
	if (!inc)
		return false;
	if (sw && sw <= UPM_MAX_SWAPPINESS) {
		uint64_t seq = v->max_seq - UPM_MIN_GENS;

		if (ms[UPM_ANON] > seq && ms[UPM_FILE] < seq)
			ms[UPM_ANON] = seq;
		else if (ms[UPM_FILE] > seq && ms[UPM_ANON] < seq)
			ms[UPM_FILE] = seq;
	}
	for (t = min_type(sw); t <= max_type(sw); t++) {
		if (ms[t] <= v->min_seq[t])
			continue;
		reset_ctrl_pos(v, t, true);
		v->min_seq[t] = ms[t];
		v->st.min_seq_incs++;
		success = true;
	}
	return success;
}

/* ---------------------------------------------------------- selection */

static int cmp_pos(const void *a, const void *b)
{
	int64_t x = (*(struct entry *const *)a)->pos, y = (*(struct entry *const *)b)->pos;

	return (x > y) - (x < y);
}

/* Type, oldest effective sequence, page size and eligibility are fixed
 * before ranking. Use the cookie only to make replay order canonical. */
static int cmp_score(const struct entry *a, const struct entry *b)
{
	if (a->tier != b->tier)
		return a->tier - b->tier;
	if (refs_of(a) != refs_of(b))
		return (int)refs_of(a) - (int)refs_of(b);
	if (a->ws != b->ws)
		return a->ws - b->ws;
	if (a->cost != b->cost)
		return a->cost > b->cost ? 1 : -1;
	return b->swapcache - a->swapcache;
}

static int cmp_candidate(const void *a, const void *b)
{
	const struct entry *x = *(struct entry *const *)a, *y = *(struct entry *const *)b;
	int d = cmp_score(x, y);

	return d ? d : (x->cookie > y->cookie) - (x->cookie < y->cookie);
}

/* SplitMix64, discarding the incomplete residue cycle before reduction. */
static uint32_t draw_below(uint64_t *state, uint32_t bound)
{
	uint64_t x, reject = -(uint64_t)bound % bound;

	do {
		x = mix(*state);
		*state += UINT64_C(0x9e3779b97f4a7c15);
	} while (x < reject);
	return (uint32_t)(x % bound);
}

static void order_candidates(struct entry **items, uint32_t n, uint32_t take,
			     uint64_t seed, struct upm_select_info *info)
{
	uint32_t first = take, end = take, i;

	qsort(items, n, sizeof(*items), cmp_candidate);
	if (take == n || cmp_score(items[take - 1], items[take]))
		return;
	while (first && !cmp_score(items[first - 1], items[take]))
		first--;
	while (end < n && !cmp_score(items[end], items[take]))
		end++;
	info->tie_size = end - first;
	info->tie_drawn = take - first;
	/* Partial Fisher-Yates on [first, end). Earlier groups stay intact. */
	for (i = first; i < take; i++) {
		uint32_t j = i + draw_below(&seed, end - i);
		struct entry *tmp = items[i];

		items[i] = items[j];
		items[j] = tmp;
	}
}

static void nominate(struct upm_vec *v, struct entry *e, uint64_t seq, struct upm_pick *pick)
{
	/* Preserve the effective generation at isolation even if min_seq moves. */
	e->seq = seq;
	e->state = ST_SELECTED;
	v->nselected++;
	pick->cookie = e->cookie;
	pick->type = e->type;
	pick->tier = e->tier;
	pick->nr_pages = e->nr_pages;
	pick->seq = seq;
	v->st.selected++;
	v->st.selected_pages += e->nr_pages;
}

/* scan_folios(): returns scanned pages, 0 when nothing could be isolated */
static uint64_t scan_type(struct upm_vec *v, uint64_t nr_to_scan, uint32_t type, uint32_t tier,
			  struct upm_pick *picks, uint32_t cap, uint32_t *npicks,
			  struct upm_select_info *info, const uint64_t *seed)
{
	uint64_t scanned = 0, isolated = 0, sorted = 0;
	uint64_t remaining = nr_to_scan < UPM_MAX_BATCH ? nr_to_scan : UPM_MAX_BATCH;
	uint64_t old = v->min_seq[type];
	uint32_t hist = hist_of(old), i, n = 0, candidates = 0;

	if (upm_nr_gens(v, type) == UPM_MIN_GENS)
		return 0;
	if (seed)
		remaining -= info->scanned;
	for (i = 0; i < v->cfg.capacity; i++) {
		struct entry *e = &v->e[i];

		if (e->state == ST_RESIDENT && e->type == type && eff_seq(v, e) == old)
			v->scratch[n++] = e;
	}
	if (n > 1)
		qsort(v->scratch, n, sizeof(*v->scratch), cmp_pos);
	for (i = 0; i < n && remaining && *npicks < cap; i++) {
		struct entry *e = v->scratch[i];
		uint32_t refs = refs_of(e), t = upm_tier_of(refs, e->ws);

		scanned += e->nr_pages;
		if (t > tier || refs + e->ws == UPM_REFS_MAX + 1) {	/* protected */
			count_protected(v, e, hist, t);
			if (refs + e->ws != UPM_REFS_MAX + 1)
				info->protected_pages += e->nr_pages;
			inc_gen(v, e);
			head_insert(v, e);
			sorted += e->nr_pages;
			v->st.protected_moves++;
		} else if (!e->eligible) {
			inc_gen(v, e);
			tail_insert(v, e);
			sorted += e->nr_pages;
			info->ineligible_pages += e->nr_pages;
			v->st.ineligible_moves++;
		} else if (seed) {
			/* Compact the visited prefix without touching the unscanned tail. */
			v->scratch[candidates++] = e;
		} else {
			nominate(v, e, old, &picks[(*npicks)++]);
			isolated += e->nr_pages;
		}
		remaining--;
		if (isolated >= UPM_MIN_BATCH)
			break;
	}
	if (seed) {
		uint32_t take = candidates < cap ? candidates : cap;

		info->scanned += scanned;
		if (take > UPM_MIN_BATCH)
			take = UPM_MIN_BATCH;
		if (take) {
			order_candidates(v->scratch, candidates, take, *seed, info);
			for (i = 0; i < take; i++)
				nominate(v, v->scratch[i], old, &picks[(*npicks)++]);
			isolated = take;
		}
	}
	info->sorted += sorted;
	return isolated || !remaining ? scanned : 0;
}

static int select_batch(struct upm_vec *v, uint32_t sw, uint64_t nr_to_scan,
			struct upm_pick *picks, uint32_t cap, struct upm_select_info *info,
			const uint64_t *seed)
{
	struct upm_select_info local;
	uint32_t type, i, npicks = 0;
	uint64_t scanned = 0;

	if (!info)
		info = &local;
	memset(info, 0, sizeof(*info));
	if (!v || !picks || !cap || sw > UPM_SWAPPINESS_ANON_ONLY || !nr_to_scan ||
	    (seed && v->large_folios))
		return v ? fail(v, UPM_E_INVAL) : UPM_E_INVAL;

	if (evictable_min_seq(v, sw) + UPM_MIN_GENS > v->max_seq) {
		info->need_aging = true;
		info->status = UPM_NEED_AGING;
		v->st.need_aging++;
		return UPM_NEED_AGING;
	}
	type = upm_get_type_to_scan(v, sw);
	for (i = min_type(sw); i <= max_type(sw); i++) {
		uint32_t tier = upm_get_tier_idx(v, type);

		info->type = type;
		info->tier = tier;
		scanned = scan_type(v, nr_to_scan, type, tier, picks, cap, &npicks, info, seed);
		if (scanned)
			break;
		type = !type;
	}
	if (!seed)
		info->scanned = scanned;
	info->picked = npicks;
	try_inc_min_seq(v, sw);
	if (evictable_min_seq(v, sw) + UPM_MIN_GENS > v->max_seq) {
		info->need_aging = true;
		v->st.need_aging += !npicks;
	}
	if (npicks) {
		info->status = UPM_OK;
		return UPM_OK;
	}
	info->status = info->need_aging ? UPM_NEED_AGING : UPM_NO_CANDIDATE;
	if (info->status == UPM_NO_CANDIDATE)
		v->st.no_candidate++;
	return info->status;
}

int upm_select(struct upm_vec *v, uint32_t sw, uint64_t nr_to_scan,
	       struct upm_pick *picks, uint32_t cap, struct upm_select_info *info)
{
	return select_batch(v, sw, nr_to_scan, picks, cap, info, NULL);
}

int upm_select_seeded(struct upm_vec *v, uint32_t sw, uint64_t nr_to_scan,
		      struct upm_pick *picks, uint32_t cap, struct upm_select_info *info,
		      uint64_t seed)
{
	return select_batch(v, sw, nr_to_scan, picks, cap, info, &seed);
}

enum replace_mode { REPLACE_FULL, REPLACE_TRIM, REPLACE_COOLED };

static struct upm_vec *replace_file_run(const struct upm_vec *v, const struct upm_pick *old,
					uint32_t batches, const uint64_t *cold,
					const uint64_t *cooled, uint32_t words, uint64_t seed,
					struct upm_pick *next, struct upm_select_info *info,
					enum replace_mode mode, struct upm_pick *spare)
{
	struct upm_vec *copy;
	uint32_t i, batch, count, n = 0, extra = 0;
	uint64_t seq;

	if (!info)
		return NULL;
	*info = (struct upm_select_info){ .type = UPM_FILE, .status = UPM_E_INVAL };
	if (!v || !old || !cold || !words || !next || v->large_folios ||
	    !batches || batches > UPM_REPLACE_BATCHES || (mode == REPLACE_COOLED && !cooled))
		return NULL;
	count = batches * UPM_REPLACE_PAGES;
	if (v->nselected != count) {
		info->status = UPM_E_STATE;
		return NULL;
	}
	for (i = 0; i < count; i++)
		if (old + i == next || next + i == old || spare == old + i || spare == next + i)
			return NULL;
	copy = clone_vec(v);
	if (!copy) {
		info->status = UPM_E_NOMEM;
		return NULL;
	}

	seq = old[0].seq;
	info->tier = upm_get_tier_idx(copy, UPM_FILE);
	/* Collect before withdrawing. If the first draw exhausted this
	 * generation, min_seq may now point at younger resident pages.
	 */
	for (i = 0; i < copy->cfg.capacity; i++) {
		struct entry *e = &copy->e[i];
		uint64_t word = e->cookie / 64;

		if (e->state == ST_FREE || e->type != UPM_FILE)
			continue;
		if (word >= words || !(cold[word] & (UINT64_C(1) << (e->cookie % 64)))) {
			e->eligible = 0;
			continue;
		}
		if ((e->state == ST_SELECTED ? e->seq : eff_seq(copy, e)) != seq ||
		    e->tier > info->tier || refs_of(e) + e->ws == UPM_REFS_MAX + 1)
			continue;
		/* Each entry belongs to at most one group. Collect the second
		 * group from the far end before withdrawing current nominations.
		 */
		if (e->eligible)
			copy->scratch[n++] = e;
		else if (cooled && e->state == ST_RESIDENT &&
			 (cooled[word] & (UINT64_C(1) << (e->cookie % 64))))
			copy->scratch[copy->cfg.capacity - ++extra] = e;
	}
	/* Withdrawing each pick also catches duplicates. Only the staged
	 * vector accounts the superseded batches and retains the cold filter.
	 */
	info->status = UPM_E_STATE;
	for (i = 0; i < count; i++) {
		const struct upm_pick *p = &old[i];
		int32_t idx = hmap_get(&copy->map, p->cookie);
		struct entry *e;
		bool eligible;

		if (idx < 0)
			goto discard;
		e = &copy->e[idx];
		if (p->type != UPM_FILE || e->type != p->type || p->nr_pages != 1 ||
		    p->tier != e->tier || p->seq != seq || e->seq != seq)
			goto discard;
		eligible = e->eligible;
		if (upm_withdraw(copy, p->cookie) != UPM_OK)
			goto discard;
		e->eligible = eligible;
	}
	/* Check the whole suffix before publishing any picks. Even a trimmed
	 * replacement must keep every command nonempty.
	 */
	if (n < count && (mode == REPLACE_FULL || n <= count - UPM_REPLACE_PAGES)) {
		info->scanned = n;
		info->status = UPM_NO_CANDIDATE;
		goto discard;
	}
	/* Each bounded draw consumes the ranked prefix. The remaining
	 * candidates in the window stay eligible and the untouched tail
	 * supplies new entries in the same scan order as scan_type().
	 */
	if (n > UPM_MAX_BATCH)
		qsort(copy->scratch, n, sizeof(*copy->scratch), cmp_pos);
	for (batch = 0; batch < batches; batch++) {
		uint32_t offset = batch * UPM_REPLACE_PAGES;
		uint32_t pool = n - offset;
		struct upm_select_info *draw = &info[batch];

		if (pool > UPM_MAX_BATCH)
			pool = UPM_MAX_BATCH;
		if (batch)
			*draw = (struct upm_select_info){ .type = UPM_FILE, .tier = info->tier };
		draw->scanned = pool;
		draw->picked = pool < UPM_REPLACE_PAGES ? pool : UPM_REPLACE_PAGES;
		order_candidates(copy->scratch + offset, pool, draw->picked, seed + batch, draw);
		for (i = offset; i < offset + draw->picked; i++)
			nominate(copy, copy->scratch[i], seq, &next[i]);
		draw->status = UPM_OK;
	}
	if (spare)
		*spare = (struct upm_pick){ 0 };
	if (n < count && extra) {
		struct upm_select_info *last = &info[batches - 1];
		struct entry **items = copy->scratch + (copy->cfg.capacity - extra);
		uint32_t take = count - n;

		if (extra > UPM_MAX_BATCH) {
			qsort(items, extra, sizeof(*items), cmp_pos);
			extra = UPM_MAX_BATCH;
		}
		if (take > extra)
			take = extra;
		order_candidates(items, extra, take, seed + (batches - 1), last);
		for (i = 0; i < take; i++) {
			items[i]->eligible = 1;
			nominate(copy, items[i], seq, &next[n + i]);
		}
		last->picked += take;
		/* Only a one-page deficit admits a spare. Rank the remaining
		 * cooled group afresh, excluding the primary and preserving
		 * the primary's tie statistics and the command size.
		 */
		if (spare && count - n == 1 && extra > 1) {
			struct upm_select_info tie = { 0 };

			order_candidates(items + 1, extra - 1, 1, seed + batches, &tie);
			items[1]->eligible = 1;
			nominate(copy, items[1], seq, spare);
		}
	}
	return copy;
discard:
	upm_destroy(copy);
	return NULL;
}

struct upm_vec *upm_replace_file_run(const struct upm_vec *v, const struct upm_pick *old,
				     uint32_t batches, const uint64_t *cold, uint32_t words,
				     uint64_t seed, struct upm_pick *next,
				     struct upm_select_info *info)
{
	return replace_file_run(v, old, batches, cold, NULL, words, seed, next, info,
				REPLACE_FULL, NULL);
}

struct upm_vec *upm_replace_file_trim(const struct upm_vec *v, const struct upm_pick *old,
				      uint32_t batches, const uint64_t *cold, uint32_t words,
				      uint64_t seed, struct upm_pick *next,
				      struct upm_select_info *info)
{
	return replace_file_run(v, old, batches, cold, NULL, words, seed, next, info,
				REPLACE_TRIM, NULL);
}

struct upm_vec *upm_replace_file_cooled(const struct upm_vec *v, const struct upm_pick *old,
					uint32_t batches, const uint64_t *cold,
					const uint64_t *cooled, uint32_t words, uint64_t seed,
					struct upm_pick *next, struct upm_select_info *info)
{
	return replace_file_run(v, old, batches, cold, cooled, words, seed, next, info,
				REPLACE_COOLED, NULL);
}

struct upm_vec *upm_replace_file_spare(const struct upm_vec *v, const struct upm_pick *old,
				       uint32_t batches, const uint64_t *cold,
				       const uint64_t *cooled, uint32_t words, uint64_t seed,
				       struct upm_pick *next, struct upm_select_info *info,
				       struct upm_pick *spare)
{
	if (!spare) {
		if (info)
			info->status = UPM_E_INVAL;
		return NULL;
	}
	return replace_file_run(v, old, batches, cold, cooled, words, seed, next, info,
				REPLACE_COOLED, spare);
}

struct upm_vec *upm_replace_file(const struct upm_vec *v,
				 const struct upm_pick old[UPM_REPLACE_PAGES],
				 const uint64_t *cold, uint32_t words, uint64_t seed,
				 struct upm_pick next[UPM_REPLACE_PAGES],
				 struct upm_select_info *info)
{
	return upm_replace_file_run(v, old, 1, cold, words, seed, next, info);
}

/* --------------------------------------------------------- feedback */

int upm_confirm(struct upm_vec *v, uint64_t cookie)
{
	struct entry *e;
	int32_t i;

	if (!v)
		return UPM_E_INVAL;
	i = hmap_get(&v->map, cookie);
	if (i < 0)
		return fail(v, UPM_E_NOENT);
	e = &v->e[i];
	if (e->state != ST_SELECTED)
		return fail(v, UPM_E_STATE);
	/* lru_gen_eviction() */
	v->evicted[hist_of(v->min_seq[e->type])][e->type][e->tier] += e->nr_pages;
	shadow_put(v, e);
	v->st.reclaimed++;
	v->st.reclaimed_pages += e->nr_pages;
	free_entry(v, e);
	return UPM_OK;
}

int upm_reject(struct upm_vec *v, uint64_t cookie, enum upm_reject_reason why)
{
	struct entry *e;
	int32_t i;
	bool active = why == UPM_REJ_ACTIVATED;

	if (!v || (unsigned int)why >= UPM_REJ_REASONS)
		return v ? fail(v, UPM_E_INVAL) : UPM_E_INVAL;
	i = hmap_get(&v->map, cookie);
	if (i < 0)
		return fail(v, UPM_E_NOENT);
	e = &v->e[i];
	if (e->state != ST_SELECTED)
		return fail(v, UPM_E_STATE);
	e->state = ST_RESIDENT;
	v->nselected--;
	if (!active && folio_seq(v, e, false) == v->min_seq[e->type]) {
		/* don't add rejected folios to the oldest generation */
		e->referenced = 0;
		e->field = 0;
		active = true;
	}
	e->seq = folio_seq(v, e, active);
	e->tier = (uint8_t)upm_tier_of(refs_of(e), e->ws);
	head_insert(v, e);
	v->st.rejected[why]++;
	v->st.rejected_pages += e->nr_pages;
	return UPM_OK;
}

int upm_withdraw(struct upm_vec *v, uint64_t cookie)
{
	struct entry *e;
	int32_t i;

	if (!v)
		return UPM_E_INVAL;
	i = hmap_get(&v->map, cookie);
	if (i < 0)
		return fail(v, UPM_E_NOENT);
	e = &v->e[i];
	if (e->state != ST_SELECTED)
		return fail(v, UPM_E_STATE);
	/* Nomination preserved heat and position. The oldest generation may
	 * have advanced while the entry was outside the scan.
	 */
	e->seq = e->seq > v->max_seq ? v->max_seq : eff_seq(v, e);
	e->eligible = 0;
	e->state = ST_RESIDENT;
	v->nselected--;
	v->st.rejected[UPM_REJ_KEEP]++;
	v->st.rejected_pages += e->nr_pages;
	return UPM_OK;
}

/* ---------------------------------------------------- introspection */

uint64_t upm_max_seq(const struct upm_vec *v) { return v->max_seq; }
uint64_t upm_min_seq(const struct upm_vec *v, uint32_t t) { return v->min_seq[t]; }
uint32_t upm_tracked(const struct upm_vec *v) { return v->tracked; }
uint32_t upm_selected_count(const struct upm_vec *v) { return v->nselected; }
uint32_t upm_window(const struct upm_vec *v) { return v->cfg.window; }
const struct upm_stats *upm_get_stats(const struct upm_vec *v) { return &v->st; }

int upm_page_info(const struct upm_vec *v, uint64_t cookie, struct upm_page_info *out)
{
	const struct entry *e;
	int32_t i = hmap_get(&v->map, cookie);

	if (i < 0)
		return UPM_E_NOENT;
	e = &v->e[i];
	out->type = e->type;
	out->seq = eff_seq(v, e);
	out->gen_age = (uint32_t)(v->max_seq - out->seq);
	out->refs = refs_of(e);
	out->tier = upm_tier_of(out->refs, e->ws);
	out->workingset = e->ws;
	out->eligible = e->eligible;
	out->selected = e->state == ST_SELECTED;
	out->nr_pages = e->nr_pages;
	return UPM_OK;
}

uint64_t upm_hist_evicted(const struct upm_vec *v, uint32_t h, uint32_t t, uint32_t tier)
{
	return v->evicted[h % UPM_HIST][t][tier];
}

uint64_t upm_hist_refaulted(const struct upm_vec *v, uint32_t h, uint32_t t, uint32_t tier)
{
	return v->refaulted[h % UPM_HIST][t][tier];
}

uint64_t upm_hist_protected(const struct upm_vec *v, uint32_t h, uint32_t t, uint32_t tier)
{
	return v->protected_[h % UPM_HIST][t][tier];
}

int upm_selfcheck(const struct upm_vec *v)
{
	uint32_t i, used = 0, sel = 0, large = 0;

	for (i = 0; i < v->cfg.capacity; i++) {
		const struct entry *e = &v->e[i];

		if (e->state == ST_FREE)
			continue;
		used++;
		large += e->nr_pages > 1;
		sel += e->state == ST_SELECTED;
		if (hmap_get(&v->map, e->cookie) != (int32_t)i)
			return -1;
		if (e->seq > v->max_seq)
			return -2;
		if (e->state == ST_RESIDENT && v->max_seq - eff_seq(v, e) >= v->cfg.window)
			return -3;
	}
	if (used != v->tracked || sel != v->nselected || large != v->large_folios ||
	    used + v->nfree != v->cfg.capacity)
		return -4;
	if (v->max_seq - v->min_seq[0] + 1 > v->cfg.window + 1 ||
	    v->max_seq - v->min_seq[1] + 1 > v->cfg.window + 1)
		return -5;
	return 0;
}
