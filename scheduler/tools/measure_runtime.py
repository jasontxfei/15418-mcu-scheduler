#!/usr/bin/env python3
"""Build, flash, and extract runtime hardware results for APP_MODE=runtime."""

import argparse
import csv
import hashlib
import itertools
import json
import pathlib
import re
import statistics
import subprocess
import time

from measure_sequential import GCC, PROGRAM_TOOLS, PROJECT, configure_clock, run


WORKLOAD_NAMES = [
    'fir_32x64_t8',
    'fir_32x64_t32',
    'fir_4x512_t16',
    'fir_2x1024_t16',
    'fir_32x1_t8',
    'thresh_16x64',
    'thresh_4x256',
    'fir_mixed_32_t32',
    'mixed_fir16_thresh16',
    'mixed_fir4_thresh8_coarse',
    'mixed_m4only_cap',
    'mixed_mispredicted',
    'dag_12ch_fir_thresh',
    'dag_10ch_fir_thresh_reduce',
    'fp32_biquad_16x64',
    'mixed_fp32_12_thresh_12',
    'sort_data_dep_24x64',
    'fir_halo_stream_16x128',
]

POLICIES = ['m4_only', 'greedy', 'static', 'steal', 'cost_aware', 'static_aot']
TRACE_POLICIES = ['greedy', 'static', 'steal', 'cost_aware', 'static_aot']
OP_NAMES = {
    0: 'noop',
    1: 'fir',
    2: 'threshold',
    3: 'reduce',
    4: 'fp32_biquad',
    5: 'sort',
}


def read_symbols():
    """Reads rbench_*, rworker_*, and rt_shared symbols from both core ELFs.

    Returns:
        Tuple (symbols_dict, (shared_address, shared_size_bytes)).
    """
    symbols, shared = {}, []
    for core in ['proj_cm0p', 'proj_cm4']:
        elf = PROJECT / core / 'build/last_config' / f'{core}.elf'
        listing = subprocess.check_output(
            [GCC / 'arm-none-eabi-nm', '-S', elf], text=True
        )
        for line in listing.splitlines():
            fields = line.split()
            if len(fields) != 4:
                continue
            address, size, _kind, name = fields
            if name == 'rt_shared':
                shared.append((int(address, 16), int(size, 16)))
            if name.startswith(('rbench_', 'rworker_')):
                symbols[name] = (int(address, 16), int(size, 16))
    assert len(shared) == 2 and shared[0] == shared[1], shared
    assert shared[0][0] == 0x08043800 and shared[0][1] <= 0x4000, shared
    return symbols, shared[0]


def inspect(out, symbols, shared):
    """Polls rbench_status via OpenOCD and extracts all runtime result arrays.

    Args:
        out: Output directory for OpenOCD script and logs.
        symbols: Mapping of symbol names to (address, size_bytes).
        shared: Tuple (address, size_bytes) of rt_shared.

    Returns:
        Dict mapping symbol names and shared headers to 32-bit word lists.
    """
    status = symbols['rbench_status'][0]
    commands = [
        'set ENABLE_ACQUIRE 0',
        'source [find interface/kitprog3.cfg]',
        'source [find target/psoc6.cfg]',
        'init',
        'targets psoc6.cpu.cm4',
        'set finished 0',
        'for {set i 0} {$i < 160} {incr i} {',
        f'  set s [lindex [read_memory 0x{status:08x} 32 1] 0]',
        '  if {$s == 2 || $s == 3} {set finished 1; break}',
        '  sleep 500',
        '}',
        'if {!$finished} {error "runtime benchmark did not complete"}',
        'halt',
    ]
    for name, (address, size) in sorted(symbols.items()):
        assert size % 4 == 0, (name, size)
        for offset in range(0, size // 4, 256):
            count = min(256, size // 4 - offset)
            commands.append(
                f'echo "RT_RESULT {name} {offset}='
                f'[read_memory 0x{address + offset * 4:08x} 32 {count}]"'
            )
    address, size = shared
    commands += [
        f'echo "RT_RESULT shared_header 0=[read_memory 0x{address:08x} 32 22]"',
        f'echo "RT_RESULT shared_end_guard 0='
        f'[read_memory 0x{address + size - 4:08x} 32 1]"',
        'resume',
        'shutdown',
    ]
    config = out / 'inspect.cfg'
    config.write_text('\n'.join(commands) + '\n')
    log = out / 'debugger.log'
    run(
        [
            PROGRAM_TOOLS / 'openocd/bin/openocd',
            '-s',
            PROGRAM_TOOLS / 'openocd/scripts',
            '-f',
            config,
        ],
        log,
        timeout=180,
    )
    raw = {}
    for line in log.read_text().splitlines():
        match = re.fullmatch(r'RT_RESULT (\w+) (\d+)=(.*)', line)
        if match:
            name, offset, data = match.groups()
            target = raw.setdefault(name, [])
            assert len(target) == int(offset), (name, offset, len(target))
            target.extend(int(x, 0) for x in data.split())
    return raw


def exact_additive_optimum(jobs, wake_ticks):
    """Computes the exact non-contention makespan optimum for independent jobs.

    Args:
        jobs: List of job interval dicts with est_m4_ticks, est_m0_ticks,
            and m0_eligible fields.
        wake_ticks: M0+ IPC wakeup latency in common timer ticks.

    Returns:
        Tuple (best_ticks, best_m4_job_count).
    """
    groups = {}
    for j in jobs:
        key = (j['est_m4_ticks'], j['est_m0_ticks'], j['m0_eligible'])
        groups[key] = groups.get(key, 0) + 1
    items = list(groups.items())
    fixed_m4 = sum(k[0] * cnt for k, cnt in items if not k[2])
    var_items = [(k[0], k[1], cnt) for k, cnt in items if k[2]]
    ranges = [range(cnt + 1) for _e4, _e0, cnt in var_items]

    best_ticks = None
    best_m4_jobs = None
    for counts_on_m0 in itertools.product(*ranges):
        sum_m4 = fixed_m4
        sum_m0 = 0
        m0_jobs = 0
        m4_jobs = sum(cnt for k, cnt in items if not k[2])
        for (e4, e0, cnt), k0 in zip(var_items, counts_on_m0):
            k4 = cnt - k0
            sum_m4 += k4 * e4
            sum_m0 += k0 * e0
            m4_jobs += k4
            m0_jobs += k0
        m0_total = (wake_ticks + sum_m0) if m0_jobs > 0 else 0
        mk = max(sum_m4, m0_total)
        if best_ticks is None or mk < best_ticks:
            best_ticks = mk
            best_m4_jobs = m4_jobs
    return best_ticks, best_m4_jobs


def static_model_prediction(jobs, wake_ticks):
    """Models on-device greedy EFT placement without contention.

    Args:
        jobs: List of job dicts with est_m4_ticks, est_m0_ticks, m0_eligible.
        wake_ticks: M0+ wakeup latency in timer ticks.

    Returns:
        Tuple (predicted_ticks, m4_job_count).
    """
    order = sorted(
        range(len(jobs)),
        key=lambda i: (
            -max(jobs[i]['est_m4_ticks'], jobs[i]['est_m0_ticks']),
            i,
        ),
    )
    avail = [0, 0]
    m0_used = 0
    m4_used = 0
    for idx in order:
        j = jobs[idx]
        f0 = avail[0] + j['est_m4_ticks']
        f1 = (
            (avail[1] + (wake_ticks if m0_used == 0 else 0) + j['est_m0_ticks'])
            if j['m0_eligible']
            else None
        )
        if f1 is None or f0 <= f1:
            avail[0] = f0
            m4_used += 1
        else:
            avail[1] = f1
            m0_used += 1
    return max(avail[0], avail[1]), m4_used


def summarize(raw, clock):
    """Validates hardware runtime measurements and constructs JSON summaries.

    Args:
        raw: Extracted SRAM symbol dictionary.
        clock: Expected CM4 frequency in MHz (100 or 150).

    Returns:
        Dictionary with calibration, measurements, comparisons, and traces.
    """
    def one(name):
        return raw[name][0]

    assert one('rbench_status') == 2, {
        k: v
        for k, v in raw.items()
        if k not in ['rbench_cal', 'rbench_results', 'rbench_traces_buf']
    }
    assert one('rbench_error') == one('rworker_error') == 0
    timer = clock * 1_000_000 // (2 if clock > 100 else 1)
    assert one('rbench_core_clock_hz') == clock * 1_000_000
    assert one('rbench_timer_clock_hz') == one('rworker_clock_hz') == timer
    assert one('rbench_timer_ready') == 1
    assert one('rbench_prechecks') == 6
    assert one('rbench_cal_count') == 38
    assert one('rbench_records') == 18 * 6
    assert one('rbench_traces') == 18 * 5

    guard_begin = raw['shared_header'][0]
    ready = raw['shared_header'][1]
    assert guard_begin == one('shared_end_guard') == 0x52544D36
    assert ready == 1

    scale = 1_000_000 / timer
    wake_ticks = one('rbench_wake_ticks')
    claim_ticks = one('rbench_claim_ticks')
    contend_fir = one('rbench_contend_fir_x1024') / 1024.0
    contend_thr = one('rbench_contend_thr_x1024') / 1024.0

    cal_w = one('rbench_cal_words')
    assert cal_w == 39 and len(raw['rbench_cal']) == 38 * cal_w
    cal_rows = []
    for off in range(0, len(raw['rbench_cal']), cal_w):
        (
            op,
            core,
            kernel,
            jobs,
            samples,
            taps,
            trials,
            verified,
            *ticks,
        ) = raw['rbench_cal'][off : off + cal_w]
        assert trials == verified == 31
        med_ticks = statistics.median(ticks)
        per_job = (med_ticks / jobs) * scale if jobs else med_ticks * scale
        cal_rows.append(
            dict(
                op=OP_NAMES[op],
                core='M4' if core == 0 else 'M0+',
                kernel=kernel,
                jobs=jobs,
                samples=samples,
                taps=taps,
                batch_us_median=med_ticks * scale,
                per_job_us_median=per_job,
                ticks_median=med_ticks,
            )
        )

    rec_w = one('rbench_record_words')
    assert rec_w == 110 and len(raw['rbench_results']) == 108 * rec_w
    rows = []
    policy_map = {0: 0, 2: 1, 3: 2, 4: 3, 5: 4, 6: 5}
    for off in range(0, len(raw['rbench_results']), rec_w):
        (
            wid,
            policy_enum,
            jobs,
            nf,
            nt,
            nr,
            nfp,
            ns,
            has_deps,
            trials,
            verified,
            *rest,
        ) = raw['rbench_results'][off : off + rec_w]
        assert trials == verified == 31 and wid < 18
        ticks, m4, m0 = rest[:31], rest[31:62], rest[62:93]
        plan_ticks, sm4, sm0, lm4, lm0, skip_trials = rest[93:99]
        assert all(a + b == jobs for a, b in zip(m4, m0))
        pol_idx = policy_map[policy_enum]
        rows.append(
            dict(
                workload_id=wid,
                workload=WORKLOAD_NAMES[wid],
                policy=POLICIES[pol_idx],
                jobs=jobs,
                fir_jobs=nf,
                thresh_jobs=nt,
                reduce_jobs=nr,
                fp32_jobs=nfp,
                sort_jobs=ns,
                has_deps=bool(has_deps),
                ticks=ticks,
                m4_jobs=m4,
                m0_jobs=m0,
                batch_us_median=statistics.median(ticks) * scale,
                batch_us_min=min(ticks) * scale,
                batch_us_max=max(ticks) * scale,
                m4_jobs_median=statistics.median(m4),
                m0_jobs_median=statistics.median(m0),
                plan_us=plan_ticks * scale,
                steals_m4_total=sm4,
                steals_m0_total=sm0,
                locks_m4_total=lm4,
                locks_m0_total=lm0,
                m0_skipped_trials=skip_trials,
            )
        )

    tr_w = one('rbench_trace_words')
    assert tr_w == 271 and len(raw['rbench_traces_buf']) == 90 * tr_w
    traces = []
    trace_pol_map = {
        2: 'greedy',
        3: 'static',
        4: 'steal',
        5: 'cost_aware',
        6: 'static_aot',
    }
    for off in range(0, len(raw['rbench_traces_buf']), tr_w):
        (
            wid,
            policy_enum,
            jobs,
            elapsed,
            overlap,
            m4_busy,
            m0_busy,
            m4_jobs,
            m0_jobs,
            plan_ticks,
            m0_skipped,
            sm4,
            sm0,
            lm4,
            lm0,
            *flat,
        ) = raw['rbench_traces_buf'][off : off + tr_w]
        pol_name = trace_pol_map[policy_enum]
        intervals = []
        for j in range(jobs):
            op, samples, taps, owner, s, e, est4, est0 = flat[j * 8 : j * 8 + 8]
            assert owner < 2 and s <= e <= elapsed, (wid, pol_name, j, s, e)
            if wid == 10 and j < 8:
                assert owner == 0, 'M4-only capability violated!'
            intervals.append(
                dict(
                    job_id=j,
                    op=OP_NAMES[op],
                    samples=samples,
                    taps=taps,
                    core='M4' if owner == 0 else 'M0+',
                    start_tick=s,
                    end_tick=e,
                    est_m4_ticks=est4,
                    est_m0_ticks=est0,
                    m0_eligible=not (wid == 10 and j < 8),
                )
            )
        if wid == 12:
            for c in range(12):
                assert (
                    intervals[c]['end_tick'] <= intervals[12 + c]['start_tick']
                )
        elif wid == 13:
            for c in range(10):
                assert (
                    intervals[c]['end_tick'] <= intervals[10 + c]['start_tick']
                )
                assert (
                    intervals[10 + c]['end_tick'] <= intervals[20]['start_tick']
                )
        traces.append(
            dict(
                workload_id=wid,
                workload=WORKLOAD_NAMES[wid],
                policy=pol_name,
                jobs=jobs,
                elapsed_us=elapsed * scale,
                overlap_us=overlap * scale,
                m4_busy_us=m4_busy * scale,
                m0_busy_us=m0_busy * scale,
                m4_jobs=m4_jobs,
                m0_jobs=m0_jobs,
                plan_us=plan_ticks * scale,
                m0_skipped=bool(m0_skipped),
                steals_m4=sm4,
                steals_m0=sm0,
                locks_m4=lm4,
                locks_m0=lm0,
                intervals=intervals,
            )
        )

    comparisons = []
    for wid, wname in enumerate(WORKLOAD_NAMES):
        wrows = {r['policy']: r for r in rows if r['workload_id'] == wid}
        seq = wrows['m4_only']['batch_us_median']
        entry = dict(
            workload_id=wid,
            workload=wname,
            jobs=wrows['m4_only']['jobs'],
            has_deps=wrows['m4_only']['has_deps'],
            m4_only_us=seq,
        )
        for p in TRACE_POLICIES:
            entry[f'{p}_us'] = wrows[p]['batch_us_median']
            entry[f'{p}_speedup'] = seq / wrows[p]['batch_us_median']
            entry[f'{p}_m0_jobs'] = wrows[p]['m0_jobs_median']
        if not wrows['m4_only']['has_deps']:
            tr_static = next(
                t
                for t in traces
                if t['workload_id'] == wid and t['policy'] == 'static'
            )
            opt_ticks, opt_m4_jobs = exact_additive_optimum(
                tr_static['intervals'], wake_ticks
            )
            stat_ticks, stat_m4_jobs = static_model_prediction(
                tr_static['intervals'], wake_ticks
            )
            entry['static_model_us'] = stat_ticks * scale
            entry['exact_opt_model_us'] = opt_ticks * scale
            entry['static_vs_opt_ratio'] = (
                stat_ticks / opt_ticks if opt_ticks else 1.0
            )
            entry['exact_opt_m4_jobs'] = opt_m4_jobs
            entry['static_model_m4_jobs'] = stat_m4_jobs
        comparisons.append(entry)

    return dict(
        wake_us=wake_ticks * scale,
        claim_us=claim_ticks * scale,
        contention=dict(
            fir_slowdown=contend_fir,
            thr_slowdown=contend_thr,
            m0_slowdown=0.04,
        ),
        fir_kernels=raw['rbench_fir_kernel'],
        thresh_kernels=raw['rbench_thresh_kernel'],
        calibration=cal_rows,
        measurements=rows,
        comparisons=comparisons,
        traces=traces,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=pathlib.Path, required=True)
    parser.add_argument(
        '--clock-mhz', type=int, choices=[100, 150], default=150
    )
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    configure_clock(args.clock_mhz)

    print(f'Building APP_MODE=runtime at {args.clock_mhz} MHz...', flush=True)
    run(
        ['make', 'build', '-j4', 'APP_MODE=runtime', 'BENCH_OPT=-O2'],
        out / 'build.log',
    )
    print('Programming PSoC 6 dual-core image...', flush=True)
    run(
        ['make', 'program', 'APP_MODE=runtime', 'BENCH_OPT=-O2'],
        out / 'program.log',
        timeout=180,
    )
    image = PROJECT / 'build/app_combined.hex'
    (out / 'app_combined.hex').write_bytes(image.read_bytes())
    symbols, shared = read_symbols()
    raw = inspect(out, symbols, shared)
    (out / 'raw.json').write_text(json.dumps(raw, indent=2) + '\n')
    summary = summarize(raw, args.clock_mhz)
    commit = subprocess.check_output(
        ['git', 'rev-parse', 'HEAD'], cwd=PROJECT, text=True
    ).strip()
    result = dict(
        clock_mhz=args.clock_mhz,
        optimization='O2',
        collected_unix=time.time(),
        shared_address=hex(shared[0]),
        shared_bytes=shared[1],
        hex_sha256=hashlib.sha256(image.read_bytes()).hexdigest(),
        source_commit=commit,
        control={
            k: v
            for k, v in raw.items()
            if k
            not in ['rbench_cal', 'rbench_results', 'rbench_traces_buf']
        },
        **summary,
    )
    (out / 'results.json').write_text(json.dumps(result, indent=2) + '\n')

    with (out / 'summary.csv').open('w', newline='') as f:
        fields = [
            'workload_id',
            'workload',
            'jobs',
            'has_deps',
            'm4_only_us',
            'greedy_us',
            'static_us',
            'steal_us',
            'cost_aware_us',
            'static_aot_us',
            'greedy_speedup',
            'static_speedup',
            'steal_speedup',
            'cost_aware_speedup',
            'static_aot_speedup',
        ]
        writer = csv.DictWriter(f, fieldnames=fields, extrasaction='ignore')
        writer.writeheader()
        writer.writerows(summary['comparisons'])

    c_info = summary['contention']
    print(
        f"PASS ({args.clock_mhz} MHz): wake={summary['wake_us']:.2f}us, "
        f"claim={summary['claim_us']:.2f}us, "
        f"contend_fir={c_info['fir_slowdown'] * 100:.1f}%, "
        f"contend_thr={c_info['thr_slowdown'] * 100:.1f}%",
        flush=True,
    )
    for c in summary['comparisons']:
        print(
            f"{c['workload']:26s} | M4={c['m4_only_us']:7.2f} | "
            f"G={c['greedy_us']:7.2f}({c['greedy_speedup']:.2f}x) | "
            f"S={c['static_us']:7.2f}({c['static_speedup']:.2f}x) | "
            f"W={c['steal_us']:7.2f}({c['steal_speedup']:.2f}x) | "
            f"C={c['cost_aware_us']:7.2f}({c['cost_aware_speedup']:.2f}x) | "
            f"AOT={c['static_aot_us']:7.2f}({c['static_aot_speedup']:.2f}x)",
            flush=True,
        )


if __name__ == '__main__':
    main()
