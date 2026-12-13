/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM upager

#if !defined(_TRACE_UPAGER_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_UPAGER_H
#include <linux/tracepoint.h>

#ifndef _TRACE_UPAGER_PAYLOAD_TYPES
#define _TRACE_UPAGER_PAYLOAD_TYPES
struct upager_tp_reclaim_write_begin {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 memcg_id;
	u64 target_pages;
	u64 wait_nominal_budget_ns;
};
struct upager_tp_reclaim_write_end {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	s32 rc;
	u64 reclaimed_pages;
	u64 pure_wait_ns;
	u64 total_write_ns;
	u32 rounds;
	u64 userspace_reclaimed_pages;
	u32 fallback_mask;
	u64 hook_entries;
	u64 submitted;
	u64 terminal_count;
	u64 skip_no_daemon;
	u64 skip_busy;
	u64 skip_no_candidate;
	u64 skip_budget;
	u64 skip_signal;
};
struct upager_tp_victim_req_submit {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 req_id;
	u64 slot_epoch;
	u16 nr_slots;
	u64 limit_ns;
	u64 round_deadline_ns;
	u64 budget_deadline_ns;
};
struct upager_tp_victim_req_complete {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 req_id;
	u64 slot_epoch;
	s32 selected_slot;
	u8 terminal;
	u64 wait_ns;
	u64 reclaimed_pages;
	u8 reply_consumed;
};
struct upager_tp_victim_reply_drop {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 req_id;
	u64 slot_epoch;
	u64 rx_req_id;
	u64 rx_epoch;
	s32 slot;
	u8 drop_reason;
};
struct upager_tp_classic_userspace_isolate {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 req_id;
	u64 slot_epoch;
	s32 selected_slot;
	u64 scanned_pages;
	u64 isolated_pages;
};
struct upager_tp_classic_scan_account {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 memcg_id;
	u8 scan_class;
	u8 lru;
	u32 fallback_mask;
	u64 scanned_pages;
	u64 reclaimed_pages;
};
struct upager_tp_native_semantic {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 memcg_id;
	u16 native_semantic_id;
	u8 action;
};
struct upager_tp_non_admin_bypass {
	u16 abi_version;
	u8 ctx_class;
	u64 write_id;
	u64 memcg_id;
	u8 reason;
	u64 wait_ns;
};
#endif

TRACE_EVENT(reclaim_write_begin,
	TP_PROTO(const struct upager_tp_reclaim_write_begin *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, memcg_id)
		__field(u64, target_pages)
		__field(u64, wait_nominal_budget_ns)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->memcg_id = p->memcg_id;
		__entry->target_pages = p->target_pages;
		__entry->wait_nominal_budget_ns = p->wait_nominal_budget_ns;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(reclaim_write_end,
	TP_PROTO(const struct upager_tp_reclaim_write_end *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(s32, rc)
		__field(u64, reclaimed_pages)
		__field(u64, pure_wait_ns)
		__field(u64, total_write_ns)
		__field(u32, rounds)
		__field(u64, userspace_reclaimed_pages)
		__field(u32, fallback_mask)
		__field(u64, hook_entries)
		__field(u64, submitted)
		__field(u64, terminal_count)
		__field(u64, skip_no_daemon)
		__field(u64, skip_busy)
		__field(u64, skip_no_candidate)
		__field(u64, skip_budget)
		__field(u64, skip_signal)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->rc = p->rc;
		__entry->reclaimed_pages = p->reclaimed_pages;
		__entry->pure_wait_ns = p->pure_wait_ns;
		__entry->total_write_ns = p->total_write_ns;
		__entry->rounds = p->rounds;
		__entry->userspace_reclaimed_pages = p->userspace_reclaimed_pages;
		__entry->fallback_mask = p->fallback_mask;
		__entry->hook_entries = p->hook_entries;
		__entry->submitted = p->submitted;
		__entry->terminal_count = p->terminal_count;
		__entry->skip_no_daemon = p->skip_no_daemon;
		__entry->skip_busy = p->skip_busy;
		__entry->skip_no_candidate = p->skip_no_candidate;
		__entry->skip_budget = p->skip_budget;
		__entry->skip_signal = p->skip_signal;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(victim_req_submit,
	TP_PROTO(const struct upager_tp_victim_req_submit *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, req_id)
		__field(u64, slot_epoch)
		__field(u16, nr_slots)
		__field(u64, limit_ns)
		__field(u64, round_deadline_ns)
		__field(u64, budget_deadline_ns)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->req_id = p->req_id;
		__entry->slot_epoch = p->slot_epoch;
		__entry->nr_slots = p->nr_slots;
		__entry->limit_ns = p->limit_ns;
		__entry->round_deadline_ns = p->round_deadline_ns;
		__entry->budget_deadline_ns = p->budget_deadline_ns;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(victim_req_complete,
	TP_PROTO(const struct upager_tp_victim_req_complete *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, req_id)
		__field(u64, slot_epoch)
		__field(s32, selected_slot)
		__field(u8, terminal)
		__field(u64, wait_ns)
		__field(u64, reclaimed_pages)
		__field(u8, reply_consumed)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->req_id = p->req_id;
		__entry->slot_epoch = p->slot_epoch;
		__entry->selected_slot = p->selected_slot;
		__entry->terminal = p->terminal;
		__entry->wait_ns = p->wait_ns;
		__entry->reclaimed_pages = p->reclaimed_pages;
		__entry->reply_consumed = p->reply_consumed;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(victim_reply_drop,
	TP_PROTO(const struct upager_tp_victim_reply_drop *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, req_id)
		__field(u64, slot_epoch)
		__field(u64, rx_req_id)
		__field(u64, rx_epoch)
		__field(s32, slot)
		__field(u8, drop_reason)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->req_id = p->req_id;
		__entry->slot_epoch = p->slot_epoch;
		__entry->rx_req_id = p->rx_req_id;
		__entry->rx_epoch = p->rx_epoch;
		__entry->slot = p->slot;
		__entry->drop_reason = p->drop_reason;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(classic_userspace_isolate,
	TP_PROTO(const struct upager_tp_classic_userspace_isolate *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, req_id)
		__field(u64, slot_epoch)
		__field(s32, selected_slot)
		__field(u64, scanned_pages)
		__field(u64, isolated_pages)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->req_id = p->req_id;
		__entry->slot_epoch = p->slot_epoch;
		__entry->selected_slot = p->selected_slot;
		__entry->scanned_pages = p->scanned_pages;
		__entry->isolated_pages = p->isolated_pages;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(classic_scan_account,
	TP_PROTO(const struct upager_tp_classic_scan_account *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, memcg_id)
		__field(u8, scan_class)
		__field(u8, lru)
		__field(u32, fallback_mask)
		__field(u64, scanned_pages)
		__field(u64, reclaimed_pages)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->memcg_id = p->memcg_id;
		__entry->scan_class = p->scan_class;
		__entry->lru = p->lru;
		__entry->fallback_mask = p->fallback_mask;
		__entry->scanned_pages = p->scanned_pages;
		__entry->reclaimed_pages = p->reclaimed_pages;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(native_semantic,
	TP_PROTO(const struct upager_tp_native_semantic *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, memcg_id)
		__field(u16, native_semantic_id)
		__field(u8, action)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->memcg_id = p->memcg_id;
		__entry->native_semantic_id = p->native_semantic_id;
		__entry->action = p->action;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

TRACE_EVENT(non_admin_bypass,
	TP_PROTO(const struct upager_tp_non_admin_bypass *p),
	TP_ARGS(p),
	TP_STRUCT__entry(
		__field(u16, abi_version)
		__field(u8, ctx_class)
		__field(u64, write_id)
		__field(u64, memcg_id)
		__field(u8, reason)
		__field(u64, wait_ns)
	),
	TP_fast_assign(
		__entry->abi_version = p->abi_version;
		__entry->ctx_class = p->ctx_class;
		__entry->write_id = p->write_id;
		__entry->memcg_id = p->memcg_id;
		__entry->reason = p->reason;
		__entry->wait_ns = p->wait_ns;
	),
	TP_printk("abi=%u ctx=%u write=%llu", __entry->abi_version,
		  __entry->ctx_class, (unsigned long long)__entry->write_id)
);

#endif

#include <trace/define_trace.h>
