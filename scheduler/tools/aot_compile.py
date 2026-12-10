#!/usr/bin/env python3
"""Host-side AOT heterogeneous schedule compiler (XLA-inspired).

Reads calibrated hardware JSONs (runtime-results-150.json and
runtime-results-100.json), models shared-SRAM bus contention during core overlap,
solves exact contention-aware partitions for independent batches and discrete-event
DAG schedules for dependency graphs, and emits scheduler/shared/aot_schedules.h.
"""
import itertools
import json
import pathlib

BENCH_DIR = pathlib.Path(__file__).resolve().parents[1] / 'benchmarks'
OUT_HEADER = pathlib.Path(__file__).resolve().parents[1] / 'shared' / 'aot_schedules.h'


def extract_contention_factors(data, clock_mhz):
    """Extract M4 FIR/Threshold slowdown factors under concurrent M0+ execution."""
    if 'contention' in data and data['contention'].get('fir_slowdown', 0) > 0:
        c = data['contention']
        return c['fir_slowdown'], c['thr_slowdown'], c.get('m0_slowdown', 0.04)

    # Fallback: estimate from overlapping vs solo M4 job durations in traces.
    timer = clock_mhz * 1_000_000 // (2 if clock_mhz > 100 else 1)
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
            ov = any(
                min(iv['end_tick'], b['end_tick']) > max(iv['start_tick'], b['start_tick'])
                for b in m0_ivs
            )
            if iv['op'] == 'fir':
                (fir_ov if ov else fir_solo).append(dur / max(iv['est_m4_ticks'], 1))
            elif iv['op'] == 'threshold':
                (thr_ov if ov else thr_solo).append(dur / max(iv['est_m4_ticks'], 1))
    a_fir = (sum(fir_ov) / len(fir_ov)) / (sum(fir_solo) / len(fir_solo)) - 1.0 if (fir_ov and fir_solo) else (0.09 if clock_mhz == 150 else 0.11)
    a_thr = (sum(thr_ov) / len(thr_ov)) / (sum(thr_solo) / len(thr_solo)) - 1.0 if (thr_ov and thr_solo) else (0.125 if clock_mhz == 150 else 0.13)
    return max(0.0, a_fir), max(0.0, a_thr), 0.04


def contention_makespan(s4, s0, wake_ticks, alpha_fir, alpha_thr, alpha0):
    b4 = sum(j['est_m4_ticks'] for j in s4)
    if not s0:
        return float(b4)
    b0 = sum(j['est_m0_ticks'] for j in s0)
    if b0 <= 0:
        return float(b4) + wake_ticks * 0.25
    w_fir = sum(j['est_m0_ticks'] for j in s0 if j['op'] in ('fir', 'fp32_biquad'))
    w_thr = b0 - w_fir
    alpha4 = (w_fir * alpha_fir + w_thr * alpha_thr) / b0
    r4 = max(0.0, b4 - wake_ticks)
    t4_ov = r4 * (1.0 + alpha4)
    t0_ov = b0 * (1.0 + alpha0)
    if t0_ov <= t4_ov:
        mk = max(float(b4), float(wake_ticks)) + t0_ov * (alpha4 / (1.0 + alpha4))
    else:
        mk = float(wake_ticks) + float(b0) + t4_ov * (alpha0 / (1.0 + alpha0))
    return mk + 0.25 * wake_ticks


def solve_independent(jobs, wake_ticks, alpha_fir, alpha_thr, alpha0):
    groups = {}
    for j in jobs:
        key = (j['op'], j['est_m4_ticks'], j['est_m0_ticks'], j['m0_eligible'])
        groups.setdefault(key, []).append(j)
    items = list(groups.items())
    fixed_m4 = [j for k, grp in items if not k[3] for j in grp]
    var_groups = [grp for k, grp in items if k[3]]
    ranges = [range(len(grp) + 1) for grp in var_groups]

    best_mk = None
    best_split = None
    for counts_m0 in itertools.product(*ranges):
        s4 = list(fixed_m4)
        s0 = []
        for grp, k0 in zip(var_groups, counts_m0):
            # Take largest est_m4 ties stably
            s0.extend(grp[:k0])
            s4.extend(grp[k0:])
        mk = contention_makespan(s4, s0, wake_ticks, alpha_fir, alpha_thr, alpha0)
        if best_mk is None or mk < best_mk - 1e-6:
            best_mk = mk
            best_split = (s4, s0)

    s4, s0 = best_split
    s4.sort(key=lambda j: (-j['est_m4_ticks'], j['job_id']))
    s0.sort(key=lambda j: (-j['est_m0_ticks'], j['job_id']))
    return [j['job_id'] for j in s4], [j['job_id'] for j in s0], best_mk


def simulate_dag(jobs, m4_list, m0_list, deps, wake_ticks, handoff_ticks, alpha_fir, alpha_thr, alpha0):
    """Discrete-event contention-aware DAG schedule simulator."""
    lists = [list(m4_list), list(m0_list)]
    idx = [0, 0]
    avail = [0.0, float(wake_ticks) if m0_list else 0.0]
    finish = {}
    core_of = {}
    running = [None, None]  # (job_id, start, end, rem_work_ticks, op)

    # Step through completion events cleanly
    t = 0.0
    # First check deadlock-free topological feasibility
    done_set = set()
    sim_idx = [0, 0]
    while len(done_set) < len(jobs):
        progressed = False
        for c in (0, 1):
            while sim_idx[c] < len(lists[c]):
                jid = lists[c][sim_idx[c]]
                if all(p in done_set for p in deps[jid]):
                    done_set.add(jid)
                    sim_idx[c] += 1
                    progressed = True
                else:
                    break
        if not progressed:
            return None

    # Exact event-driven simulation with overlap slowdown
    done_set = set()
    rem = [0.0, 0.0]
    active_job = [None, None]

    def can_start(c, cur_t):
        if active_job[c] is not None or idx[c] >= len(lists[c]):
            return False
        if cur_t < avail[c] - 1e-9:
            return False
        jid = lists[c][idx[c]]
        for p in deps[jid]:
            if p not in finish:
                return False
            ready_t = finish[p] + (handoff_ticks if core_of[p] != c else 0.0)
            if cur_t < ready_t - 1e-9:
                return False
        return True

    def next_ready_time(c):
        if active_job[c] is not None or idx[c] >= len(lists[c]):
            return float('inf')
        jid = lists[c][idx[c]]
        rt = avail[c]
        for p in deps[jid]:
            if p not in finish:
                return float('inf')
            rt = max(rt, finish[p] + (handoff_ticks if core_of[p] != c else 0.0))
        return rt

    while len(done_set) < len(jobs):
        started = True
        while started:
            started = False
            for c in (0, 1):
                if can_start(c, t):
                    jid = lists[c][idx[c]]
                    idx[c] += 1
                    active_job[c] = jid
                    rem[c] = float(jobs[jid]['est_m4_ticks' if c == 0 else 'est_m0_ticks'])
                    started = True

        # Compute current rates under overlap
        both = active_job[0] is not None and active_job[1] is not None
        if both:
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
            max(0.0, next_ready_time(0) - t),
            max(0.0, next_ready_time(1) - t),
        )
        dt = min(dt_fin0, dt_fin1, dt_wake if dt_wake > 1e-9 else float('inf'))
        assert dt < float('inf') and dt >= 0.0
        t += dt
        if active_job[0] is not None:
            rem[0] -= dt * rate0
            if rem[0] <= 1e-6:
                jid = active_job[0]
                finish[jid] = t
                core_of[jid] = 0
                avail[0] = t
                done_set.add(jid)
                active_job[0] = None
        if active_job[1] is not None:
            rem[1] -= dt * rate1
            if rem[1] <= 1e-6:
                jid = active_job[1]
                finish[jid] = t
                core_of[jid] = 1
                avail[1] = t
                done_set.add(jid)
                active_job[1] = None

    return t


def solve_dag(wid, jobs, wake_ticks, alpha_fir, alpha_thr, alpha0):
    handoff = wake_ticks * 0.5
    best_mk = None
    best_lists = None

    if wid == 12:
        # 12 channels: 0..11 FIR -> 12..23 Threshold
        deps = {j: [] for j in range(24)}
        for c in range(12):
            deps[12 + c] = [c]
        for k_fir_m0 in range(0, 5):
            for k_thr_m0 in range(0, 13):
                # Assign channels 0..k_fir_m0-1 FIR to M0+
                m0_firs = list(range(k_fir_m0))
                m4_firs = list(range(k_fir_m0, 12))
                # Try two Threshold orderings: M0+ takes M4's channels first vs own channels first
                thr_candidates = [
                    [12 + c for c in range(12 - k_thr_m0, 12)],  # M4-produced first
                    [12 + c for c in range(k_thr_m0)],             # M0+-produced first
                ]
                for m0_thrs in thr_candidates:
                    m0_thr_set = set(m0_thrs)
                    m4_thrs = [12 + c for c in range(12) if (12 + c) not in m0_thr_set]
                    m4_list = m4_firs + m4_thrs
                    m0_list = m0_firs + m0_thrs
                    mk = simulate_dag(jobs, m4_list, m0_list, deps, wake_ticks, handoff, alpha_fir, alpha_thr, alpha0)
                    if mk is not None and (best_mk is None or mk < best_mk - 1e-6):
                        best_mk = mk
                        best_lists = (m4_list, m0_list)
    elif wid == 13:
        # 10 channels: 0..9 FIR -> 10..19 Threshold -> 20 Reduce
        deps = {j: [] for j in range(21)}
        for c in range(10):
            deps[10 + c] = [c]
        deps[20] = list(range(10, 20))
        for k_fir_m0 in range(0, 5):
            for k_thr_m0 in range(0, 11):
                for red_core in (0, 1):
                    m0_firs = list(range(k_fir_m0))
                    m4_firs = list(range(k_fir_m0, 10))
                    thr_candidates = [
                        [10 + c for c in range(10 - k_thr_m0, 10)],
                        [10 + c for c in range(k_thr_m0)],
                    ]
                    for m0_thrs in thr_candidates:
                        m0_thr_set = set(m0_thrs)
                        m4_thrs = [10 + c for c in range(10) if (10 + c) not in m0_thr_set]
                        m4_list = m4_firs + m4_thrs + ([20] if red_core == 0 else [])
                        m0_list = m0_firs + m0_thrs + ([20] if red_core == 1 else [])
                        mk = simulate_dag(jobs, m4_list, m0_list, deps, wake_ticks, handoff, alpha_fir, alpha_thr, alpha0)
                        if mk is not None and (best_mk is None or mk < best_mk - 1e-6):
                            best_mk = mk
                            best_lists = (m4_list, m0_list)
    else:
        raise ValueError(wid)

    return best_lists[0], best_lists[1], best_mk


def compile_for_clock(clock_mhz):
    data = json.loads((BENCH_DIR / f'runtime-results-{clock_mhz}.json').read_text())
    timer = clock_mhz * 1_000_000 // (2 if clock_mhz > 100 else 1)
    scale = 1_000_000 / timer
    wake_ticks = round(data['wake_us'] / scale)
    a_fir, a_thr, a0 = extract_contention_factors(data, clock_mhz)
    plans = []
    print(f'=== AOT Compile {clock_mhz} MHz (wake={wake_ticks} ticks, alpha_fir={a_fir:.3f}, alpha_thr={a_thr:.3f}, alpha0={a0:.3f}) ===')
    for wid in range(18):
        tr = next(t for t in data['traces'] if t['workload_id'] == wid and t['policy'] == 'static')
        jobs = tr['intervals']
        if wid in (12, 13):
            m4_list, m0_list, mk = solve_dag(wid, jobs, wake_ticks, a_fir, a_thr, a0)
        else:
            m4_list, m0_list, mk = solve_independent(jobs, wake_ticks, a_fir, a_thr, a0)
        assert sorted(m4_list + m0_list) == list(range(len(jobs)))
        plans.append((tr['workload'], m4_list, m0_list, mk * scale))
        print(f"  wid={wid:2d} {tr['workload']:26s} -> M4={len(m4_list):2d}, M0+={len(m0_list):2d}, pred={mk*scale:7.2f}us")
    return plans


def format_array(items):
    padded = list(items) + [0] * (32 - len(items))
    return '{' + ', '.join(f'{x}U' for x in padded) + '}'


def emit_header(plans_150, plans_100):
    lines = [
        '#ifndef MCU_SCHEDULER_AOT_SCHEDULES_H',
        '#define MCU_SCHEDULER_AOT_SCHEDULES_H',
        '',
        '#include "runtime.h"',
        '',
        '/* Auto-generated by tools/aot_compile.py. Do not edit manually. */',
        'typedef struct',
        '{',
        '    uint8_t m4_count;',
        '    uint8_t m0_count;',
        '    uint8_t m0_skipped;',
        '    uint8_t reserved;',
        '    uint8_t m4_jobs[RT_MAX_JOBS];',
        '    uint8_t m0_jobs[RT_MAX_JOBS];',
        '} rt_aot_plan_t;',
        '',
    ]
    for name, plans in [('aot_plans_150', plans_150), ('aot_plans_100', plans_100)]:
        lines.append(f'static const rt_aot_plan_t {name}[18] = {{')
        for wid, (wname, m4_list, m0_list, pred_us) in enumerate(plans):
            skip = 1 if len(m0_list) == 0 else 0
            lines.append(f'    /* {wid}: {wname} (pred {pred_us:.2f} us) */')
            lines.append('    {')
            lines.append(f'        .m4_count = {len(m4_list)}U, .m0_count = {len(m0_list)}U, .m0_skipped = {skip}U, .reserved = 0U,')
            lines.append(f'        .m4_jobs = {format_array(m4_list)},')
            lines.append(f'        .m0_jobs = {format_array(m0_list)},')
            lines.append('    },')
        lines.append('};')
        lines.append('')
    lines.append('#endif')
    OUT_HEADER.write_text('\n'.join(lines) + '\n')


def main():
    p150 = compile_for_clock(150)
    p100 = compile_for_clock(100)
    emit_header(p150, p100)
    print('Wrote', OUT_HEADER)


if __name__ == '__main__':
    main()
