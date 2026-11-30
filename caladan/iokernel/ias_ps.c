#include <stdint.h>
#include <stdio.h>
#include <sys/sysinfo.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <base/hash.h>
#include <base/log.h>
#include <base/stddef.h>

#include "defs.h"
#include "ias.h"
#include "ksched.h"
#include "sched.h"

static bool is_eligible(struct ias_data *sd, struct thread *th)
{
	return th == sched_get_thread_on_core(th->core) &&
	       !th->preemptor->th &&
	       !bitmap_test(sd->reserved_rp_cores, th->core);
}

/* psextra: the app's thread limit outside of pressure handling */
static unsigned int psextra_base_limit(struct ias_data *sd)
{
	return MAX(1, (int)sd->threads_max -
		   (int)ACCESS_ONCE(*sd->p->num_resource_pressure_handlers));
}

/*
 * psextra: the app's last num_resource_pressure_handlers kthreads are
 * reserved for the handlers (the runtime, given
 * CALADAN_PS_RESERVED_KTHREADS, runs nothing else on them). Start each
 * handler on a reserved kthread on a core the app doesn't hold, so handling
 * pressure doesn't take cores from its requests. Returns false, having done
 * nothing, if there aren't enough reserved kthreads or cores for that.
 */
static bool ias_ps_run_on_reserved(struct ias_data *sd)
{
	unsigned int i, n = ACCESS_ONCE(*sd->p->num_resource_pressure_handlers);
	unsigned int num_idle = 0, started = 0;
	struct thread *th;
	uint64_t now_tsc;

	if (!n)
		return false;
	for (i = 0; i < sd->p->thread_count; i++) {
		th = &sd->p->threads[i];
		if (th->ps_reserved && !th->active && !th->preemptor->th)
			num_idle++;
	}
	if (num_idle < n || ias_num_cores_can_take(sd) < n)
		return false;

	sd->p->resource_pressure_info->last_us = now_us;
	sd->p->resource_pressure_info->status = HANDLING;
	mb();

	now_tsc = rdtsc();
	for (i = 0; i < n; i++) {
		if (ias_run_reserved_kthread(sd,
			sd->p->resource_pressure_handlers[n - 1 - i], now_tsc,
			&th))
			break;
		/* Grant exclusive access by marking the core as reserved. */
		bitmap_set(sd->reserved_ps_cores, th->core);
		log_info("psextra: handler %u on reserved kthread tid %d, core %u",
			 i, th->tid, th->core);
		started++;
	}
	/*
	 * The handlers' kthreads count against the limit, so raise it by
	 * them; otherwise a request kthread that parks during handling
	 * couldn't be woken again until it ends.
	 */
	sd->threads_limit = psextra_base_limit(sd) + started;

	/* not expected, as both were checked above: use the app's kthreads */
	for (i = 0; i < sd->p->active_thread_count && started < n; i++) {
		th = sd->p->active_threads[i];
		if (th->ps_reserved || !is_eligible(sd, th))
			continue;
		th->preemptor->th =
			sd->p->resource_pressure_handlers[n - 1 - started];
		th->preemptor->ready_tsc = now_tsc;
		barrier();
		bitmap_set(sd->reserved_ps_cores, th->core);
		sched_yield_on_core(th->core);
		log_info("psextra: handler %u on app kthread tid %d, core %u",
			 started, th->tid, th->core);
		started++;
	}
	if (unlikely(started < n))
		log_err("psextra: started %u of %u pressure handlers", started, n);
	return true;
}

static void ias_ps_preempt_core(struct ias_data *sd)
{
	unsigned int i, num_needed_cores = *sd->p->num_resource_pressure_handlers;
	struct thread *selected[num_needed_cores];
	unsigned int num_selected = 0;
	struct thread *th;
	uint64_t now_tsc;
	bool is_lc = sd->is_lc;

	sd->is_lc = true;
	/*
	 * psextra: handlers run only on the reserved kthreads; if those (or cores
	 * for them) aren't free yet, try again next interval rather than taking
	 * the app's kthreads.
	 */
	if (cfg.psextra) {
		static uint64_t skipped, last_log_us;

		if (!ias_ps_run_on_reserved(sd)) {
			skipped++;
			if (now_us - last_log_us >= ONE_SECOND) {
				log_info("psextra: %lu handling rounds deferred so far "
					 "(reserved kthreads or cores busy)", skipped);
				last_log_us = now_us;
			}
		}
		goto done;
	}

	for (i = 0;
	     i < sd->p->active_thread_count && num_selected < num_needed_cores;
	     i++) {
		th = sd->p->active_threads[i];
		if (is_eligible(sd, th))
			selected[num_selected++] = th;
	}

	while (num_selected < num_needed_cores) {
		if (unlikely(ias_add_kthread(sd) != 0))
			goto done;
		selected[num_selected++] =
			sd->p->active_threads[sd->p->active_thread_count - 1];
	}

	sd->p->resource_pressure_info->last_us = now_us;
	sd->p->resource_pressure_info->status = HANDLING;
	mb();
	if (unlikely(!ACCESS_ONCE(*sd->p->num_resource_pressure_handlers))) {
		sd->p->resource_pressure_info->status = NONE;
		goto done;
	}

	now_tsc = rdtsc();
	BUG_ON(num_selected != num_needed_cores);
	for (i = 0; i < num_selected; i++) {
		th = selected[i];
		BUG_ON(th->preemptor->th);
		th->preemptor->th =
                        sd->p->resource_pressure_handlers[--num_needed_cores];
		th->preemptor->ready_tsc = now_tsc;
		barrier();
		/* Grant exclusive access by marking the core as reserved. */
		bitmap_set(sd->reserved_ps_cores, th->core);
		sched_yield_on_core(th->core);
	}

done:
	sd->is_lc = is_lc;
}

/*
 * memcg headroom: with `memcg <dir>`, free memory is the cgroup's headroom,
 * memory.high - memory.current (negative once the cgroup is being throttled),
 * instead of the machine's free RAM. Point it at a parent cgroup holding both
 * the BE (Nu) runtime and the LC app, so the BE is told to release memory when
 * the LC's allocations eat the shared budget.
 */
static int memcg_cur_fd = -1, memcg_high_fd = -1;
static char memcg_rel[PATH_MAX]; /* the cgroup's path below the cgroup2 mount */

static int64_t memcg_read(int fd)
{
	char buf[32];
	ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);

	if (n <= 0)
		return -1;
	buf[n] = '\0';
	if (!strncmp(buf, "max", 3))
		return INT64_MAX;
	return strtoll(buf, NULL, 10);
}

int ias_ps_memcg_init(const char *dir)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/memory.current", dir);
	memcg_cur_fd = open(path, O_RDONLY);
	snprintf(path, sizeof(path), "%s/memory.high", dir);
	memcg_high_fd = open(path, O_RDONLY);
	if (memcg_cur_fd < 0 || memcg_high_fd < 0) {
		log_err("ps: can't open memcg files under %s", dir);
		return -errno;
	}
	log_info("ps: memory pressure from memcg %s headroom, low mark %u MB",
		 dir, cfg.ps_mem_low_mb);
	if (!strncmp(dir, "/sys/fs/cgroup", 14))
		dir += 14;
	snprintf(memcg_rel, sizeof(memcg_rel), "%s", dir);
	return 0;
}

/*
 * Whether a proc runs inside the watched cgroup (or a child of it). Procs
 * outside it, such as a migration destination sharing the machine, see the
 * machine's free RAM and never get the cgroup's pressure.
 */
static bool memcg_proc_inside(struct ias_data *sd)
{
	char path[64], line[PATH_MAX + 16], *c;
	size_t n = strlen(memcg_rel);
	FILE *f;

	if (memcg_cur_fd < 0)
		return true;
	if (sd->memcg_checked)
		return sd->in_memcg;
	sd->memcg_checked = true;
	sd->in_memcg = true;
	snprintf(path, sizeof(path), "/proc/%d/cgroup", sd->p->pid);
	f = fopen(path, "r");
	if (!f)
		return true;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "0::", 3))
			continue;
		c = line + 3;
		sd->in_memcg = !strncmp(c, memcg_rel, n) &&
			       (c[n] == '/' || c[n] == '\n' || c[n] == '\0');
	}
	fclose(f);
	log_info("ps: proc %d is %s the memcg", sd->p->pid,
		 sd->in_memcg ? "inside" : "outside");
	return sd->in_memcg;
}

/* The machine's free RAM in MB. */
static int64_t sys_free_mem_mbs(void)
{
	struct sysinfo info;

	BUG_ON(sysinfo(&info) != 0);
	return (int64_t)info.freeram / SIZE_MB -
	       (int64_t)((info.totalswap - info.freeswap) / SIZE_MB);
}

/* Free memory in MB, or false if memcg mode is off or has no limit set. */
static bool memcg_free_mbs(int64_t *free_mbs)
{
	static uint64_t last_us;
	static int64_t cached = INT64_MAX;
	int64_t cur, high;

	if (memcg_cur_fd < 0)
		return false;
	if (now_us - last_us >= IAS_PS_MEMCG_INTERVAL_US) {
		last_us = now_us;
		cur = memcg_read(memcg_cur_fd);
		high = memcg_read(memcg_high_fd);
		cached = (cur < 0 || high < 0 || high == INT64_MAX) ? INT64_MAX :
			 (high - cur) / (int64_t)SIZE_MB;
	}
	if (cached == INT64_MAX)
		return false;
	*free_mbs = cached;
	return true;
}

static int64_t ps_free_mem_mbs(void)
{
	struct sysinfo info;
	int64_t free_mbs, used_swap_mbs;

	if (memcg_free_mbs(&free_mbs))
		return free_mbs;

	BUG_ON(sysinfo(&info) != 0);
	used_swap_mbs = (info.totalswap - info.freeswap) / SIZE_MB;
	return (int64_t)info.freeram / SIZE_MB - used_swap_mbs;
}

/* CLOCK_REALTIME in us, to line these logs up with Nu's "Detect pressure". */
static uint64_t ps_wall_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

/*
 * lcfirst: whether @sd's congestion must not cause migration. A BE task is
 * just slower. An LC task migrates only when the machine has nothing left for
 * it: no idle core and no BE core it may take.
 */
static bool ias_ps_can_absorb(struct ias_data *sd)
{
	if (!cfg.lcfirst)
		return false;
	return !sd->is_lc || ias_num_idle_cores || ias_num_be_cores(sd);
}

/*
 * lcfirst: while an LC runtime receives proclets its receiver threads poll
 * with preemption off, taking kthreads from its requests. Give it that many
 * extra kthreads on idle or BE cores.
 */
static void ias_ps_poll_rx(struct ias_data *sd)
{
	unsigned int n = ACCESS_ONCE(sd->p->resource_pressure_info->rx_num_cores);
	unsigned int core;
	int be_pid;

	if (!n || !sd->is_lc) {
		/* Once per receive: what it got. */
		if (sd->rx_base >= 0)
			log_info("ps: rx done: pid %d added %u kthreads, %u failed tries, active %u (was %d), wall_us %lu",
				 sd->p->pid, sd->rx_added, sd->rx_failed,
				 sd->threads_active, sd->rx_base, ps_wall_us());
		sd->rx_base = -1;
		return;
	}
	if (sd->rx_base < 0) {
		sd->rx_base = sd->threads_active;
		sd->rx_added = sd->rx_failed = 0;
	}
	if (sd->threads_active >= sd->rx_base + (int)n)
		return;
	if (ias_add_be_kthread(sd, &core, &be_pid)) {
		sd->rx_failed++;
		return;
	}
	sd->rx_added++;
	if (be_pid < 0)
		log_info("ps: rx kthread added: pid %d core %u was idle, active %u (base %d, want +%u), wall_us %lu",
			 sd->p->pid, core, sd->threads_active, sd->rx_base, n,
			 ps_wall_us());
	else
		log_info("ps: rx kthread added: pid %d core %u taken from BE pid %d, active %u (base %d, want +%u), wall_us %lu",
			 sd->p->pid, core, be_pid, sd->threads_active,
			 sd->rx_base, n, ps_wall_us());
}

void ias_ps_poll(void)
{
	static bool was_low;
	bool has_pressure;
	int64_t free_ram_mbs, to_release_mem_mbs;
	struct congestion_info *congestion;
	struct resource_pressure_info *pressure;
	struct ias_data *sd;
	int pos;
	int64_t sys_free_mbs = -1, proc_free_mbs, proc_to_release_mbs;

	free_ram_mbs = ps_free_mem_mbs();
	if (free_ram_mbs < (int64_t)cfg.ps_mem_low_mb)
		to_release_mem_mbs = cfg.ps_mem_low_mb - free_ram_mbs;
	else
		to_release_mem_mbs = 0;
	if (!!to_release_mem_mbs != was_low) {
		was_low = !!to_release_mem_mbs;
		log_info("ps: free %ld MB %s low mark %u MB -> to_release %ld MB",
			 free_ram_mbs, was_low ? "below" : "back above",
			 cfg.ps_mem_low_mb, to_release_mem_mbs);
	}

	ias_for_each_proc(sd) {
		pressure = sd->p->resource_pressure_info;
		congestion = sd->p->congestion_info;
		if (cfg.psextra && sd->react_cpu_pressure) {
			unsigned int i, n = ACCESS_ONCE(
				*sd->p->num_resource_pressure_handlers);

			for (i = 0; i < sd->p->thread_count; i++)
				sd->p->threads[i].ps_reserved =
					i + n >= sd->p->thread_count;
			if (pressure->status != HANDLING)
				sd->threads_limit = psextra_base_limit(sd);
		}
		proc_free_mbs = free_ram_mbs;
		proc_to_release_mbs = to_release_mem_mbs;
		if (!memcg_proc_inside(sd)) {
			if (sys_free_mbs < 0)
				sys_free_mbs = sys_free_mem_mbs();
			proc_free_mbs = sys_free_mbs;
			proc_to_release_mbs = 0;
		}
		congestion->free_mem_mbs = MAX(0, proc_free_mbs);
		congestion->idle_num_cores = ias_num_idle_cores;
		congestion->be_num_cores = cfg.lcfirst ? ias_num_be_cores(sd) : 0;
		if (cfg.lcfirst)
			ias_ps_poll_rx(sd);
		has_pressure = false;

		if (pressure->mock) {
			pressure->to_release_mem_mbs = INT_MAX;
			has_pressure = true;
			goto update_fsm;
		}

		/* Memory pressure. */
		if (sd->react_mem_pressure) {
			pressure->to_release_mem_mbs =
				proc_to_release_mbs;
			has_pressure = proc_to_release_mbs;
		}

		/* CPU pressure. */
		if (sd->react_cpu_pressure) {
			if (sd->is_congested && !ias_ps_can_absorb(sd)) {
				sd->cpu_pressure_last_us = now_us;
				if (!sd->cpu_pressure_start_us)
					sd->cpu_pressure_start_us = now_us;
				else if (now_us - sd->cpu_pressure_start_us >=
					 cfg.ps_thresh_us) {
					if (!pressure->cpu_pressure) {
						/*
						 * Once per episode: how long the
						 * congestion lasted, and how many
						 * shorter bursts ended before the
						 * threshold since the last episode.
						 */
						log_info("ps: cpu pressure set: pid %d congested %lu us (thresh %lu), %lu shorter bursts before, wall_us %lu",
							 sd->p->pid,
							 now_us - sd->cpu_pressure_start_us,
							 cfg.ps_thresh_us,
							 sd->cpu_pressure_resets,
							 ps_wall_us());
						sd->cpu_pressure_resets = 0;
						sd->cpu_pressure_start_logged = false;
					}
					pressure->cpu_pressure = true;
					has_pressure = true;
				}
			} else if (pressure->cpu_pressure &&
				   now_us - sd->cpu_pressure_last_us <
				   cfg.ps_hold_us) {
				/* hold it, so a round moves more than the minimum */
				has_pressure = true;
			} else {
				if (sd->cpu_pressure_start_us &&
				    !pressure->cpu_pressure)
					sd->cpu_pressure_resets++;
				sd->cpu_pressure_start_us = 0;
				pressure->cpu_pressure = false;
			}
		}

	update_fsm:
		if (pressure->status == HANDLED) {
			if (cfg.psextra && sd->react_cpu_pressure)
				sd->threads_limit = psextra_base_limit(sd);
	                /* Take away the exclusive access. */
	                bitmap_for_each_set(sd->reserved_ps_cores, NCPU, pos) {
				bitmap_clear(sd->reserved_ps_cores, pos);
				/* psextra: and the cores lent for handling. */
				if (cfg.psextra && cores[pos] == sd &&
				    sd->threads_active > sd->threads_limit)
					WARN_ON(ias_idle_on_core(pos));
			}
			pressure->status = NONE;
		}

		if (pressure->status == NONE && has_pressure)
			if (pressure->last_us + IAS_PS_INTERVAL_US < now_us) {
                                ias_ps_preempt_core(sd);
				/* The first handler run of a cpu pressure episode. */
				if (pressure->cpu_pressure &&
				    !sd->cpu_pressure_start_logged &&
				    pressure->status == HANDLING) {
					sd->cpu_pressure_start_logged = true;
					log_info("ps: cpu pressure handlers started: pid %d, %lu us after congestion began, wall_us %lu",
						 sd->p->pid,
						 now_us - sd->cpu_pressure_start_us,
						 ps_wall_us());
				}
			}
        }
}
