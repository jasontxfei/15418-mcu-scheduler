#!/usr/bin/env python3
"""Host-side AOT heterogeneous schedule compiler (XLA-inspired).

Reads calibrated hardware JSONs (runtime-results-150.json and
runtime-results-100.json), models shared-SRAM bus contention during overlap,
searches independent-job partitions and benchmark DAG candidates using a
contention timing model, and emits
scheduler/shared/aot_schedules.h.
"""

import itertools
import json
import pathlib


BENCH_DIR = pathlib.Path(__file__).resolve().parents[1] / 'benchmarks'
OUT_HEADER = (
    pathlib.Path(__file__).resolve().parents[1] / 'shared' / 'aot_schedules.h'
)


def extract_contention_factors(data, clock_mhz):
    """Extracts M4 slowdown factors under concurrent M0+ execution.

    The M0+ factor defaults to an assumed 4%; it is not measured here.

    Args:
        data: Parsed benchmark JSON dictionary for one clock configuration.
        clock_mhz: M4 clock frequency in MHz (150 or 100).

    Returns:
        Tuple of (alpha_fir, alpha_thr, alpha_m0) fractional slowdowns.
    """
    if 'contention' in data and data['contention'].get('fir_slowdown', 0) > 0:
        c = data['contention']
        return c['fir_slowdown'], c['thr_slowdown'], c.get('m0_slowdown', 0.04)

    fir_ov, fir_solo = [], []
    thr_ov, thr_solo = [], []
    for tr in data['traces']:
        if tr['policy'] != 'static':
            continue
        m0_ivs = [iv for iv in tr['intervals'] if iv['core'] == 'M0+']
        for iv in tr['intervals']:
            if iv['core'] != 'M4':
                continue
            dur = iv['end_tick'] - iv['start_tick']
            overlapped = any(
                min(iv['end_tick'], b['end_tick'])
                > max(iv['start_tick'], b['start_tick'])
                for b in m0_ivs
            )
            ratio = dur / max(iv['est_m4_ticks'], 1)
            if iv['op'] == 'fir':
                (fir_ov if overlapped else fir_solo).append(ratio)
            elif iv['op'] == 'threshold':
                (thr_ov if overlapped else thr_solo).append(ratio)

    default_fir = 0.09 if clock_mhz == 150 else 0.11
    default_thr = 0.125 if clock_mhz == 150 else 0.13
    a_fir = (
        (sum(fir_ov) / len(fir_ov)) / (sum(fir_solo) / len(fir_solo)) - 1.0
        if (fir_ov and fir_solo)
        else default_fir
    )
    a_thr = (
        (sum(thr_ov) / len(thr_ov)) / (sum(thr_solo) / len(thr_solo)) - 1.0
        if (thr_ov and thr_solo)
        else default_thr
    )
    return max(0.0, a_fir), max(0.0, a_thr), 0.04


def contention_makespan(s4, s0, wake_ticks, alpha_fir, alpha_thr, alpha0):
    """Predicts independent-batch makespan accounting for bus contention.

    Args:
        s4: List of job dicts assigned to M4.
        s0: List of job dicts assigned to M0+.
        wake_ticks: M0+ IPC wakeup latency in common timer ticks.
        alpha_fir: M4 fractional slowdown while M0+ runs FIR/FP32 jobs.
        alpha_thr: M4 fractional slowdown while M0+ runs memory-heavy ops.
        alpha0: M0+ fractional slowdown while overlapping with M4.

    Returns:
        Predicted batch makespan in timer ticks.
    """
    b4 = sum(j['est_m4_ticks'] for j in s4)
    if not s0:
        return float(b4)
    b0 = sum(j['est_m0_ticks'] for j in s0)
    if b0 <= 0:
        return float(b4) + wake_ticks * 0.25

    # these two buckets approximate how M0+ traffic affects M4
    # the measured M4 penalties come from a FIR victim, not every kernel pair
    w_fir = sum(
        j['est_m0_ticks'] for j in s0 if j['op'] in ('fir', 'fp32_biquad')
    )
    w_thr = b0 - w_fir
    alpha4 = (w_fir * alpha_fir + w_thr * alpha_thr) / b0
    r4 = max(0.0, b4 - wake_ticks)
    t4_ov = r4 * (1.0 + alpha4)
    t0_ov = b0 * (1.0 + alpha0)
    if t0_ov <= t4_ov:
        makespan = max(float(b4), float(wake_ticks)) + t0_ov * (
            alpha4 / (1.0 + alpha4)
        )
    else:
        makespan = (
            float(wake_ticks) + float(b0) + t4_ov * (alpha0 / (1.0 + alpha0))
        )
    # extra setup allowance in this model, separate from kernel execution
    return makespan + 0.25 * wake_ticks


def solve_independent(jobs, wake_ticks, alpha_fir, alpha_thr, alpha0):
    """Finds the minimum-cost independent split under this timing model.

    Args:
        jobs: List of job dictionaries from the static trace.
        wake_ticks: M0+ IPC wakeup latency in timer ticks.
        alpha_fir: M4 slowdown factor under FIR/FP32 M0+ contention.
        alpha_thr: M4 slowdown factor under Threshold/Sort M0+ contention.
        alpha0: M0+ slowdown factor under M4 contention.

    Returns:
        Tuple (m4_job_ids, m0_job_ids, predicted_makespan_ticks).
    """
    groups = {}
    for j in jobs:
        key = (j['op'], j['est_m4_ticks'], j['est_m0_ticks'], j['m0_eligible'])
        groups.setdefault(key, []).append(j)
    items = list(groups.items())
    fixed_m4 = [j for key, grp in items if not key[3] for j in grp]
    var_groups = [grp for key, grp in items if key[3]]
    ranges = [range(len(grp) + 1) for grp in var_groups]

    best_mk = None
    best_split = None
    # identical modeled jobs only need split counts, not every ID permutation
    for counts_m0 in itertools.product(*ranges):
        s4 = list(fixed_m4)
        s0 = []
        for grp, k0 in zip(var_groups, counts_m0):
            s0.extend(grp[:k0])
            s4.extend(grp[k0:])
        mk = contention_makespan(
            s4, s0, wake_ticks, alpha_fir, alpha_thr, alpha0
        )
        if best_mk is None or mk < best_mk - 1e-6:
            best_mk = mk
            best_split = (s4, s0)

    s4, s0 = best_split
    s4.sort(key=lambda j: (-j['est_m4_ticks'], j['job_id']))
    s0.sort(key=lambda j: (-j['est_m0_ticks'], j['job_id']))
    return [j['job_id'] for j in s4], [j['job_id'] for j in s0], best_mk


def _is_topologically_feasible(job_count, lists, deps):
    """Checks whether fixed per-core queues can finish without deadlocking."""
    done_set = set()
    sim_idx = [0, 0]
    while len(done_set) < job_count:
        progressed = False
        for core in (0, 1):
            while sim_idx[core] < len(lists[core]):
                jid = lists[core][sim_idx[core]]
                if all(pred in done_set for pred in deps[jid]):
                    done_set.add(jid)
                    sim_idx[core] += 1
                    progressed = True
                else:
                    break
        if not progressed:
            return False
    return True


def simulate_dag(
    jobs,
    m4_list,
    m0_list,
    deps,
    wake_ticks,
    handoff_ticks,
    alpha_fir,
    alpha_thr,
    alpha0,
):
    """Simulates a fixed dual-core DAG schedule with overlap contention.

    Args:
        jobs: Sequence of job metadata dictionaries.
        m4_list: Ordered job IDs assigned to M4.
        m0_list: Ordered job IDs assigned to M0+.
        deps: Dict mapping job_id to list of predecessor job_ids.
        wake_ticks: M0+ wakeup latency in ticks.
        handoff_ticks: Cross-core producer-consumer handoff latency in ticks.
        alpha_fir: M4 contention factor against FIR/FP32 M0+ work.
        alpha_thr: M4 contention factor against memory-heavy M0+ work.
        alpha0: M0+ contention factor when overlapping with M4.

    Returns:
        Predicted total ticks, or None if the queues would deadlock.
    """
    lists = [list(m4_list), list(m0_list)]
    if not _is_topologically_feasible(len(jobs), lists, deps):
        return None

    idx = [0, 0]
    avail = [0.0, float(wake_ticks) if m0_list else 0.0]
    finish = {}
    core_of = {}
    done_set = set()
    rem = [0.0, 0.0]
    active_job = [None, None]
    cur_t = 0.0

    def can_start(core, now_t):
        if active_job[core] is not None or idx[core] >= len(lists[core]):
            return False
        if now_t < avail[core] - 1e-9:
            return False
        jid = lists[core][idx[core]]
        for pred in deps[jid]:
            if pred not in finish:
                return False
            delay = handoff_ticks if core_of[pred] != core else 0.0
            if now_t < finish[pred] + delay - 1e-9:
                return False
        return True

    def next_ready_time(core):
        if active_job[core] is not None or idx[core] >= len(lists[core]):
            return float('inf')
        jid = lists[core][idx[core]]
        ready_t = avail[core]
        for pred in deps[jid]:
            if pred not in finish:
                return float('inf')
            delay = handoff_ticks if core_of[pred] != core else 0.0
            ready_t = max(ready_t, finish[pred] + delay)
        return ready_t

    while len(done_set) < len(jobs):
        started = True
        while started:
            started = False
            for core in (0, 1):
                if can_start(core, cur_t):
                    jid = lists[core][idx[core]]
                    idx[core] += 1
                    active_job[core] = jid
                    key = 'est_m4_ticks' if core == 0 else 'est_m0_ticks'
                    rem[core] = float(jobs[jid][key])
                    started = True

        # slowdowns apply only while both cores have active jobs
        both_active = active_job[0] is not None and active_job[1] is not None
        if both_active:
            m0_op = jobs[active_job[1]]['op']
            a4 = alpha_fir if m0_op in ('fir', 'fp32_biquad') else alpha_thr
            rate0 = 1.0 / (1.0 + a4)
            rate1 = 1.0 / (1.0 + alpha0)
        else:
            rate0 = 1.0 if active_job[0] is not None else 0.0
            rate1 = 1.0 if active_job[1] is not None else 0.0

        dt_fin0 = rem[0] / rate0 if active_job[0] is not None else float('inf')
        dt_fin1 = rem[1] / rate1 if active_job[1] is not None else float('inf')
        dt_wake = min(
            max(0.0, next_ready_time(0) - cur_t),
            max(0.0, next_ready_time(1) - cur_t),
        )
        dt = min(
            dt_fin0,
            dt_fin1,
            dt_wake if dt_wake > 1e-9 else float('inf'),
        )
        assert 0.0 <= dt < float('inf')
        cur_t += dt

        for core, rate in ((0, rate0), (1, rate1)):
            if active_job[core] is None:
                continue
            rem[core] -= dt * rate
            if rem[core] <= 1e-6:
                jid = active_job[core]
                finish[jid] = cur_t
                core_of[jid] = core
                avail[core] = cur_t
                done_set.add(jid)
                active_job[core] = None

    return cur_t


def solve_dag(wid, jobs, wake_ticks, alpha_fir, alpha_thr, alpha0):
    """Searches contention-aware DAG splits and consumer orderings.

    This searches selected splits for our two benchmark graphs, not every
    possible schedule for an arbitrary DAG.

    Args:
        wid: Workload index (12 for 12-ch FIR->Thresh, 13 for 10-ch+Reduce).
        jobs: List of job dictionaries from the static trace.
        wake_ticks: M0+ wakeup latency in timer ticks.
        alpha_fir: M4 contention slowdown against FIR/FP32 M0+ work.
        alpha_thr: M4 contention slowdown against memory-heavy M0+ work.
        alpha0: M0+ contention slowdown when overlapping with M4.

    Returns:
        Tuple (m4_job_ids, m0_job_ids, predicted_makespan_ticks).
    """
    # modeled handoff allowance
    handoff = wake_ticks * 0.5
    best_mk = None
    best_lists = None

    if wid == 12:
        deps = {j: [] for j in range(24)}
        for ch in range(12):
            deps[12 + ch] = [ch]
        for k_fir_m0 in range(0, 5):
            for k_thr_m0 in range(0, 13):
                m0_firs = list(range(k_fir_m0))
                m4_firs = list(range(k_fir_m0, 12))
                thr_candidates = [
                    [12 + ch for ch in range(12 - k_thr_m0, 12)],
                    [12 + ch for ch in range(k_thr_m0)],
                ]
                for m0_thrs in thr_candidates:
                    m0_thr_set = set(m0_thrs)
                    m4_thrs = [
                        12 + ch
                        for ch in range(12)
                        if (12 + ch) not in m0_thr_set
                    ]
                    m4_list = m4_firs + m4_thrs
                    m0_list = m0_firs + m0_thrs
                    mk = simulate_dag(
                        jobs,
                        m4_list,
                        m0_list,
                        deps,
                        wake_ticks,
                        handoff,
                        alpha_fir,
                        alpha_thr,
                        alpha0,
                    )
                    if mk is not None and (
                        best_mk is None or mk < best_mk - 1e-6
                    ):
                        best_mk = mk
                        best_lists = (m4_list, m0_list)
    elif wid == 13:
        deps = {j: [] for j in range(21)}
        for ch in range(10):
            deps[10 + ch] = [ch]
        deps[20] = list(range(10, 20))
        for k_fir_m0 in range(0, 5):
            for k_thr_m0 in range(0, 11):
                for red_core in (0, 1):
                    m0_firs = list(range(k_fir_m0))
                    m4_firs = list(range(k_fir_m0, 10))
                    thr_candidates = [
                        [10 + ch for ch in range(10 - k_thr_m0, 10)],
                        [10 + ch for ch in range(k_thr_m0)],
                    ]
                    for m0_thrs in thr_candidates:
                        m0_thr_set = set(m0_thrs)
                        m4_thrs = [
                            10 + ch
                            for ch in range(10)
                            if (10 + ch) not in m0_thr_set
                        ]
                        m4_list = (
                            m4_firs + m4_thrs + ([20] if red_core == 0 else [])
                        )
                        m0_list = (
                            m0_firs + m0_thrs + ([20] if red_core == 1 else [])
                        )
                        mk = simulate_dag(
                            jobs,
                            m4_list,
                            m0_list,
                            deps,
                            wake_ticks,
                            handoff,
                            alpha_fir,
                            alpha_thr,
                            alpha0,
                        )
                        if mk is not None and (
                            best_mk is None or mk < best_mk - 1e-6
                        ):
                            best_mk = mk
                            best_lists = (m4_list, m0_list)
    else:
        raise ValueError(f'Unsupported DAG workload_id: {wid}')

    return best_lists[0], best_lists[1], best_mk


def compile_for_clock(clock_mhz):
    """Compiles AOT schedules across all 18 workloads for one clock mode.

    Args:
        clock_mhz: M4 clock frequency in MHz (150 or 100).

    Returns:
        List of (workload_name, m4_jobs, m0_jobs, predicted_us) tuples.
    """
    data = json.loads(
        (BENCH_DIR / f'runtime-results-{clock_mhz}.json').read_text()
    )
    timer = clock_mhz * 1_000_000 // (2 if clock_mhz > 100 else 1)
    scale = 1_000_000 / timer
    wake_ticks = round(data['wake_us'] / scale)
    a_fir, a_thr, a0 = extract_contention_factors(data, clock_mhz)
    plans = []
    print(
        f'=== AOT Compile {clock_mhz} MHz (wake={wake_ticks} ticks, '
        f'alpha_fir={a_fir:.3f}, alpha_thr={a_thr:.3f}, alpha0={a0:.3f}) ==='
    )
    for wid in range(18):
        tr = next(
            t
            for t in data['traces']
            if t['workload_id'] == wid and t['policy'] == 'static'
        )
        jobs = tr['intervals']
        if wid in (12, 13):
            m4_list, m0_list, mk = solve_dag(
                wid, jobs, wake_ticks, a_fir, a_thr, a0
            )
        else:
            m4_list, m0_list, mk = solve_independent(
                jobs, wake_ticks, a_fir, a_thr, a0
            )
        assert sorted(m4_list + m0_list) == list(range(len(jobs)))
        plans.append((tr['workload'], m4_list, m0_list, mk * scale))
        print(
            f"  wid={wid:2d} {tr['workload']:26s} -> "
            f'M4={len(m4_list):2d}, M0+={len(m0_list):2d}, '
            f'pred={mk * scale:7.2f}us'
        )
    return plans


def format_wrapped_array(prefix, items):
    """Formats a 32-element uint8 C initializer wrapped within 80 columns.

    Args:
        prefix: Indented field assignment prefix (ending with '= ').
        items: Job index list (zero-padded to 32 entries).

    Returns:
        List of formatted C source lines within 80 columns.
    """
    padded = list(items) + [0] * (32 - len(items))
    tokens = [f'{x}U' for x in padded]
    lines = []
    cur = prefix + '{'
    for idx, tok in enumerate(tokens):
        suffix = '},' if idx == len(tokens) - 1 else ','
        piece = tok + suffix
        sep = '' if cur.endswith('{') else ' '
        if len(cur) + len(sep) + len(piece) > 80:
            lines.append(cur)
            cur = '      ' + piece
        else:
            cur += sep + piece
    lines.append(cur)
    return lines


def emit_header(plans_150, plans_100):
    """Writes compiled schedule tables into scheduler/shared/aot_schedules.h.

    Args:
        plans_150: Compiled schedules for 150/75 MHz.
        plans_100: Compiled schedules for 100/100 MHz.
    """
    lines = [
        '#ifndef SCHEDULER_SHARED_AOT_SCHEDULES_H_',
        '#define SCHEDULER_SHARED_AOT_SCHEDULES_H_',
        '',
        '#include "runtime.h"',
        '',
        '// Auto-generated by tools/aot_compile.py. Do not edit manually.',
        'typedef struct {',
        '  uint8_t m4_count;',
        '  uint8_t m0_count;',
        '  uint8_t m0_skipped;',
        '  uint8_t reserved;',
        '  uint8_t m4_jobs[RT_MAX_JOBS];',
        '  uint8_t m0_jobs[RT_MAX_JOBS];',
        '} RtAotPlan;',
        '',
    ]
    for name, plans in [
        ('kAotPlans150', plans_150),
        ('kAotPlans100', plans_100),
    ]:
        lines.append(f'static const RtAotPlan {name}[18] = {{')
        for wid, (wname, m4_list, m0_list, pred_us) in enumerate(plans):
            skip = 1 if len(m0_list) == 0 else 0
            lines.append(f'  // {wid}: {wname} (pred {pred_us:.2f} us)')
            lines.append('  {')
            lines.extend([
                f'    .m4_count = {len(m4_list)}U,',
                f'    .m0_count = {len(m0_list)}U,',
                f'    .m0_skipped = {skip}U,',
                '    .reserved = 0U,',
            ])
            lines.extend(format_wrapped_array('    .m4_jobs = ', m4_list))
            lines.extend(format_wrapped_array('    .m0_jobs = ', m0_list))
            lines.append('  },')
        lines.append('};')
        lines.append('')
    lines.append('#endif  // SCHEDULER_SHARED_AOT_SCHEDULES_H_')
    OUT_HEADER.write_text('\n'.join(lines) + '\n')


def main():
    plans_150 = compile_for_clock(150)
    plans_100 = compile_for_clock(100)
    emit_header(plans_150, plans_100)
    print('Wrote', OUT_HEADER)


if __name__ == '__main__':
    main()
