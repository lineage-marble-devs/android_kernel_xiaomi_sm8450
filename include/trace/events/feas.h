// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 */

#undef TRACE_SYSTEM
#define TRACE_SYSTEM feas

#if !defined(_TRACE_FEAS_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_FEAS_H
#include <linux/tracepoint.h>

TRACE_EVENT(feas_frame,
	TP_PROTO(u64 producer, u32 fps, u64 dt, u32 load, u32 next_load,
		 u32 gpu, int level),
	TP_ARGS(producer, fps, dt, load, next_load, gpu, level),
	TP_STRUCT__entry(
		__field(u64, producer)
		__field(u32, fps)
		__field(u64, dt_ns)
		__field(u32, load)
		__field(u32, next_load)
		__field(u32, gpu_tail)
		__field(int, level)
	),
	TP_fast_assign(
		__entry->producer = producer;
		__entry->fps = fps;
		__entry->dt_ns = dt;
		__entry->load = load;
		__entry->next_load = next_load;
		__entry->gpu_tail = gpu;
		__entry->level = level;
	),
	TP_printk("producer=%llu target_fps=%u dt_ns=%llu load=%u next_load=%u gpu_tail=%u level=%d",
		  __entry->producer, __entry->fps, __entry->dt_ns,
		  __entry->load, __entry->next_load, __entry->gpu_tail,
		  __entry->level)
);

TRACE_EVENT(feas_limits,
	TP_PROTO(int level, bool rescue, bool touch),
	TP_ARGS(level, rescue, touch),
	TP_STRUCT__entry(
		__field(int, level)
		__field(bool, rescue)
		__field(bool, touch)
	),
	TP_fast_assign(
		__entry->level = level;
		__entry->rescue = rescue;
		__entry->touch = touch;
	),
	TP_printk("level=%d rescue=%d touch=%d", __entry->level,
		  __entry->rescue, __entry->touch)
);
#endif
#include <trace/define_trace.h>
