#!/usr/bin/env python3
"""Compare Elden diagnostic workloads without reusing capture-specific line cuts.

The output contains data derived from the supplied logs; choose a private output
directory. Matching uses draw/bind counts, never FPS or timing outcomes. The
heuristic scene epochs do not establish identical cameras or thermal conditions.
"""
import argparse
import bisect
import csv
import hashlib
import json
import math
import re
import statistics as st
from collections import defaultdict
from pathlib import Path

def linear_assignment(costs):
    """Minimum-cost rectangular assignment; standard Hungarian potentials.

    Rows must not exceed columns. Dummy columns implement unmatched windows.
    Uses only the Python standard library so the analysis tool is standalone.
    """
    n=len(costs)
    if not n:return [],[]
    m=len(costs[0])
    if n>m or any(len(row)!=m for row in costs):raise ValueError('invalid cost matrix')
    u=[0.]*(n+1);v=[0.]*(m+1);p=[0]*(m+1);way=[0]*(m+1)
    for i in range(1,n+1):
        p[0]=i;j0=0;minv=[math.inf]*(m+1);used=[False]*(m+1)
        while True:
            used[j0]=True;i0=p[j0];delta=math.inf;j1=0
            for j in range(1,m+1):
                if used[j]:continue
                cur=costs[i0-1][j-1]-u[i0]-v[j]
                if cur<minv[j]:minv[j]=cur;way[j]=j0
                if minv[j]<delta:delta=minv[j];j1=j
            for j in range(m+1):
                if used[j]:u[p[j]]+=delta;v[j]-=delta
                else:minv[j]-=delta
            j0=j1
            if p[j0]==0:break
        while True:
            j1=way[j0];p[j0]=p[j1];j0=j1
            if j0==0:break
    assignment={p[j]-1:j-1 for j in range(1,m+1) if p[j]}
    return list(range(n)),[assignment[i] for i in range(n)]

def extract(pattern,text,names,out):
    m=re.search(pattern,text)
    if m:
        for name,value in zip(names,m.groups()):out[name]=float(value)
        return True
    return False

def parse(path):
    text=path.read_text();lines=text.splitlines()
    starts=[i for i,s in enumerate(lines) if s.startswith('Frame stats:')]
    windows=[]
    for i,start in enumerate(starts):
        block='\n'.join(lines[start:starts[i+1] if i+1<len(starts) else len(lines)])
        w={'index':i,'line':start+1}
        extract(r'Frame stats: ([\d.]+) FPS, worst frame ([\d.]+) ms.*?; (\d+) shader/pipeline compiles, ([\d.]+) ms; (\d+) recorder syncs; (\d+) write faults/s',block,['fps','worst_ms','compiles','compile_ms','syncs','write_faults_per_s'],w)
        extract(r'GPU thread ([\d.]+) us/draw, (\d+) draws/frame, idle ([\d.]+)%; blocked: recorder ([\d.]+)%, host copies ([\d.]+)% \(([\d.]+)/frame\), copy threads ([\d.]+)%, GPU ticks ([\d.]+)%',block,['gpu_thread_us_per_draw','draws','gpu_thread_idle_pct','blocked_recorder_pct','blocked_host_copies_pct','host_copies_per_frame','blocked_copy_threads_pct','blocked_gpu_ticks_pct'],w)
        # Both labels use steady_clock elapsed durations. Legacy 'thread-ms'
        # does not mean CLOCK_THREAD_CPUTIME_ID and includes waiting/preemption.
        extract(r'Elden costs per presented frame \((?:thread|elapsed)-ms, nested\): protect ([\d.]+) \(([\d.]+) calls\), write fault ([\d.]+), read fault ([\d.]+), resident ([\d.]+) \(allocate ([\d.]+)\), refresh ([\d.]+), bind ([\d.]+) \(buffers ([\d.]+), textures ([\d.]+)\)',block,['protect_ms','protect_calls','write_fault_ms','read_fault_ms','resident_ms','allocate_ms','refresh_ms','bind_ms','bind_buffers_ms','bind_textures_ms'],w)
        extract(r'Elden work per presented frame: residency ([\d.]+) requests -> ([\d.]+) allocs, ([\d.]+) KiB bound; image cache ([\d.]+) hits / ([\d.]+) misses; scatter ([\d.]+) ranges, ([\d.]+) saved, ([\d.]+) candidates / ([\d.]+) eligible; scene stream ([\d.]+) KiB; midframe flush ([\d.]+)',block,['residency_requests','residency_allocs','resident_bound_kib','image_hits','image_misses','scatter_ranges','scatter_saved','scatter_candidates','scatter_eligible','stream_kib','midframe_flush'],w)
        extract(r'Elden fault split .*?: drain ([\d.]+) buffer ([\d.]+) texture ([\d.]+); combined windows ([\d.]+); T# decode hits ([\d.]+) misses ([\d.]+)',block,['fault_drain_ms','fault_buffer_ms','fault_texture_ms','fault_windows','decode_hits','decode_misses'],w)
        extract(r'Elden buffer invalidation lock: ([\d.]+) requests/frame, ([\d.]+) contended/frame, ([\d.]+) elapsed-ms/frame waiting',block,['fault_lock_requests','fault_lock_contended','fault_lock_wait_ms'],w)
        extract(r'Elden render-target image cache: ([\d.]+) hits/frame, ([\d.]+) misses/frame',block,['rt_hits','rt_misses'],w)
        extract(r'Elden exact-alias image reuse: ([\d.]+) hits/frame, ([\d.]+) render-target hits/frame',block,['image_alias_hits','rt_alias_hits'],w)
        for label,key in [('host-copy','host_completion'),('ordered-signal','signal_completion')]:
            extract(r'Elden completion '+label+r': ([\d.]+) waits/frame, ([\d.]+) elapsed-ms/frame, ([\d.]+) on-CPU-ms/frame, ([\d.]+) parks/frame',block,[key+'_calls',key+'_wall_ms',key+'_cpu_ms',key+'_parks'],w)
        extract(r'Elden descriptor recording: deferred ([\d.]+) calls/frame, ([\d.]+) writes/frame, ([\d.]+) KiB/frame, ([\d.]+) payloads/frame; direct ([\d.]+), sets ([\d.]+), pack fallback ([\d.]+) calls/frame',block,['descriptor_deferred_calls','descriptor_writes','descriptor_kib','descriptor_payloads','descriptor_direct_calls','descriptor_set_calls','descriptor_fallbacks'],w)
        extract(r'Elden depth read-only: ([\d.]+) STORE_NONE passes/frame, ([\d.]+) sampled read-only draws/frame',block,['depth_store_none_passes','depth_sampled_readonly_draws'],w)
        extract(r'Elden extended T# decode cache: ([\d.]+) hits/frame, ([\d.]+) misses/frame',block,['decode_extended_hits','decode_extended_misses'],w)
        extract(r'Elden image region lookup \(sampled 1/64 misses\): ([\d.]+) samples, ([\d.]+) entries/lookup, ([\d.]+) unique overlaps/lookup, ([\d.]+)% exact, ([\d.]+)% aliased exact',block,['region_samples','region_entries_per_lookup','region_overlaps_per_lookup','region_exact_pct','region_aliased_exact_pct'],w)
        for label,key in [('compute','compute'),('depth-only','depth'),('G-buffer','gbuffer'),('other graphics','other_graphics')]:
            extract(r'CPU load '+label+r': ([\d.]+) (?:thread|elapsed)-ms/frame, ([\d.]+) binds/frame',block,[key+'_bind_ms',key+'_binds'],w)
        for label,key in [('process','process'),('stage A','stage_a'),('stage B','stage_b')]:
            extract(r'Elden CPU execution '+label+r': ([\d.]+) on-CPU-ms/frame, ([\d.]+)% of one core',block,[key+'_on_cpu_ms',key+'_single_core_pct'],w)
        extract(r'Frame pacing: median ([\d.]+) ms, stddev ([\d.]+) ms, p99 ([\d.]+) ms, (\d+) frames over 1.5x median',block,['median_ms','stddev_ms','p99_ms','slow_frames'],w)
        extract(r'Elden G-buffer stream budget: ([\d.]+) dirty candidates/frame rejected, ([\d.]+) KiB/frame',block,['rejected_count','rejected_kib'],w)
        for name in ['state','submit','profile','transfer','barrier','other']:
            extract(r'(?:Render breaks/frame: |\s)'+name+r'=([\d.]+)',block,['break_'+name],w)
        # Compact 0.1.50 diagnostics. Absent/unavailable data stays absent.
        extract(r'Elden draw coverage/frame: shadow ([\d.]+) \(FS elided ([\d.]+)\), other depth ([\d.]+) \(FS elided ([\d.]+)\), G-buffer ([\d.]+) \(VRS ([\d.]+)\), other color ([\d.]+)',block,['shadow_draws','shadow_fs_elided','other_depth_draws','other_depth_fs_elided','gbuffer_draws','gbuffer_vrs_draws','other_color_draws'],w)
        extract(r'Elden draw work/frame: direct depth candidates ([\d.]+) skipped ([\d.]+); graphics binds attempted ([\d.]+) redundant ([\d.]+) skipped ([\d.]+)',block,['depth_draw_candidates','depth_draw_skipped','graphics_bind_attempts','graphics_bind_candidates','graphics_bind_skipped'],w)
        extract(r'Elden graphics bind CPU sample: (\d+) calls \(1/64\), ([\d.]+) us/call',block,['graphics_bind_cpu_samples','graphics_bind_cpu_us'],w)
        extract(r'Elden exact texture sets/frame: hits ([\d.]+) misses ([\d.]+) \(generation ([\d.]+)\), image bindings reused ([\d.]+)',block,['texture_set_hits','texture_set_misses','texture_set_generation_misses','texture_set_images'],w)
        hot=re.search(r'Elden hot PS draws/frame \(VRS/total\):([^\n]*)',block)
        if hot:
            for hash_,vrs,total in re.findall(r'([0-9a-f]{8})=([\d.]+)/([\d.]+)',hot[1]):
                w['ps_'+hash_+'_vrs_draws']=float(vrs)
                w['ps_'+hash_+'_draws']=float(total)
        blockers=re.search(r'Elden direct depth first blocker/frame:([^\n]*)',block)
        if blockers:
            for name,count in re.findall(r'([\w/]+)=([\d.]+)',blockers[1]):
                w['depth_block_'+name.replace('/','_')]=float(count)
        w['frame_ms_from_fps']=1000/w['fps']
        w['gpu_thread_est_work_ms']=w['gpu_thread_us_per_draw']*w['draws']/1000
        w['nominal_gpu_thread_single_cpu_pct']=w['gpu_thread_est_work_ms']*w['fps']/10
        w['image_lookups']=w.get('image_hits',0)+w.get('image_misses',0)
        w['decode_lookups']=w.get('decode_hits',0)+w.get('decode_misses',0)
        windows.append(w)
    # Cohorts derived independently for each capture: each continuous >=1000 draw
    # run, separated by a below-1000 window. This does not identify actual cameras.
    run=0;active=False
    for w in windows:
        if w['draws']>=1000:
            if not active:run+=1
            active=True;w['run']=run
        else:active=False;w['run']=0
        w['load_band']='low' if w['draws']<1000 else ('medium' if w['draws']<1700 else 'high')
    # A <500-draw transition is a stronger boundary than a single dip below
    # 1000. These epochs are workload heuristics, not confirmed in-game scenes.
    epoch=0; low=True; position=0
    for w in windows:
        if w['draws']<500:
            low=True;w['scene_epoch']=0;w['scene_position']=0
        else:
            if low:epoch+=1;position=0
            low=False;position+=1;w['scene_epoch']=epoch;w['scene_position']=position
    extras=defaultdict(list);profiles=[];current=None;stalls=[];memories=[]
    for i,line in enumerate(lines):
        n=i+1
        if 'Idle stats over ' in line:
            e={'line':n}
            if extract(r'Idle stats over ([\d.]+) s: ([\d.]+) frames/s; guest SubmitDone -> GPU idle ([\d.]+) ms \(decode ([\d.]+), OnSubmit\+Flush ([\d.]+) \[draw pipe ([\d.]+): (\d+) packets, (\d+) us each; OnSubmit ([\d.]+), Flush ([\d.]+)\], draw pipe drain ([\d.]+), deferred signals ([\d.]+)\); guest waited (\d+) times, ([\d.]+) ms/frame',line,['idle_window_s','idle_fps','submit_to_idle_ms','decode_ms','on_submit_flush_ms','draw_pipe_ms','draw_pipe_packets','packet_us','on_submit_ms','flush_ms','pipe_drain_ms','deferred_signals_ms','guest_wait_count','guest_wait_ms'],e):extras['idle'].append(e)
        if line.startswith('Draw pipe:'):
            e={'line':n}
            if extract(r'Draw pipe: (\d+) draws/s pipelined, (\d+) drains/s that waited \((\d+)/s slept\), stage A waited ([\d.]+)%, stage B busy ([\d.]+)%',line,['pipe_draws_per_s','pipe_drains_per_s','pipe_sleeps_per_s','stage_a_wait_pct','stage_b_busy_pct'],e):
                extract(r'stage A copies MB/s: packets ([\d.]+) \(registers ([\d.]+), user data and flat buffers ([\d.]+)\), constant ring flat buffers ([\d.]+), stream buffers ([\d.]+); reused stream copies (\d+)/s \(([\d.]+) MB/s\)', '\n'.join(lines[i:i+5]),['pipe_packet_mb_s','pipe_register_mb_s','pipe_ud_mb_s','pipe_flat_mb_s','pipe_stream_mb_s','pipe_reused_copies_s','pipe_reused_mb_s'],e)
                extras['pipe'].append(e)
        if line.startswith('Draw preparation:'):
            e={'line':n}
            if extract(r'Draw preparation: (\d+) prepared pipelines used, (\d+) not \((\d+) workers, (\d+) scanner rebases\)',line,['prepared_used','prepared_not_used','workers','scanner_rebases'],e):extras['preparation'].append(e)
        if line.startswith('Submissions over '):
            e={'line':n}
            if extract(r'Submissions over ([\d.]+) s: (\d+)/s, vkQueueSubmit (\d+) us each, next command buffer (\d+) us each \(max both (\d+) us\)',line,['submit_window_s','submissions_per_s','vk_submit_us','next_command_us','submit_max_us'],e):extras['submissions'].append(e)
        if line.startswith('Recording syncs over '):
            e={'line':n}
            if extract(r'Recording syncs over ([\d.]+) s: (\d+)/s, (\d+) us each \(max (\d+)\), ([\d.]+) ms/s; on entry ([\d.]+) chunks, ([\d.]+) KiB queued, recorder asleep (\d+)%',line,['sync_window_s','sync_per_s','sync_us','sync_max_us','sync_ms_per_s','sync_chunks','sync_queued_kib','recorder_asleep_pct'],e):extras['recorder'].append(e)
        if line.startswith('Memory:'):
            e={'line':n}
            if extract(r'Memory: (\d+) mappings, RSS (\d+) MiB, swap (\d+) MiB, system available (\d+) MiB; GPU (\d+) MiB: VMA (\d+) \(used (\d+); images (\d+) in (\d+)\), buffer arenas (\d+) in (\d+) allocations; host protects (\d+)/s',line,['mappings','rss_mib','swap_mib','available_mib','gpu_memory_mib','vma_mib','vma_used_mib','images_mib','images_count','arena_mib','arena_allocs','host_protects_per_s'],e):memories.append(e)
        if line.startswith('GPU profile:'):
            e={'line':n,'passes':[]}
            if extract(r'GPU profile: ([\d.]+) ms/sampled display interval over (\d+) samples',line,['interval_ms','samples'],e):profiles.append(e);current=e
        if current:
            extract(r'^GPU profile quality: stride 1/(\d+), window ([\d.]+) s, valid (\d+), discarded (\d+), dropped marks (\d+)',line,['sample_stride','sample_window_s','valid_samples','discarded_samples','dropped_marks'],current)
            extract(r'^GPU detail remaining labels: (\d+), ([\d.]+) ms/sample',line,['remaining_labels','remaining_ms'],current)
            extract(r'^GPU detail shadow atlas 4096 D16: ([\d.]+) ms/sample, ([\d.]+) segments/sample',line,['shadow_atlas_ms','shadow_atlas_segments'],current)
            extract(r'^GPU detail other depth: ([\d.]+) ms/sample, ([\d.]+) segments/sample',line,['other_depth_ms','other_depth_segments'],current)
            if line.startswith('GPU hot PS labels (ms/sample, segments/sample):'):
                for hash_,ms,segments in re.findall(r'([0-9a-f]{8})=([\d.]+)/([\d.]+)',line):
                    current['ps_'+hash_+'_ms']=float(ms)
                    current['ps_'+hash_+'_segments']=float(segments)
            m=re.search(r'^GPU load (.*?): ([\d.]+) ms/sample, ([\d.]+) segments/sample',line)
            if m:
                key=m[1].replace('-','_').replace(' ','_').lower()
                current[key+'_ms']=float(m[2]);current[key+'_segments']=float(m[3])
            m=re.search(r'^\s+([\d.]+) ms/frame\s+([\d.]+)/frame\s+(.*)',line)
            if m:
                item={'line':n,'ms':float(m[1]),'segments':float(m[2]),'description':m[3]}
                shader=re.search(r'(?:ps|cs) ([0-9a-f]{16})',m[3])
                if shader:item['shader']=shader[1][-8:]
                current['passes'].append(item)
        if line.startswith('Stall:'):
            e={'line':n}
            block='\n'.join(lines[i:min(len(lines),i+5)])
            extract(r'Stall: ([\d.]+) ms frame; GPU thread on CPU ([\d.]+) ms; (\d+) images registered, ([\d.]+) MB image uploads, ([\d.]+) MB buffer uploads',block,['frame_ms','on_cpu_ms','registered_images','image_upload_mb','buffer_upload_mb'],e)
            extract(r'(\d+) draws, (\d+) dispatches, (\d+) submissions; GPU thread user ([\d.]+) ms, kernel ([\d.]+) ms, (\d+) preempted, (\d+) waits',block,['draws','dispatches','submissions','user_ms','kernel_ms','preempted','waits'],e)
            extract(r'ms in: resident ([\d.]+), protect ([\d.]+), image create ([\d.]+), image refresh ([\d.]+), staging ([\d.]+), waiting for host copies ([\d.]+)',block,['resident_ms','protect_ms','image_create_ms','image_refresh_ms','staging_ms','host_copy_wait_ms'],e)
            extract(r'GPU thread page faults (\d+) \(process (\d+)\), protection faults (\d+); protect calls (\d+) \((\d+) pages\), of which write-revoking (\d+) \((\d+) pages\)',block,['gpu_page_faults','process_page_faults','protection_faults','protect_calls','protect_pages','write_revoking_calls','write_revoking_pages'],e)
            if i:extract(r'fault handlers: (\d+) read faults ([\d.]+) ms, write faults ([\d.]+) ms',lines[i-1],['read_faults','read_fault_ms','write_fault_ms'],e)
            if 'frame_ms' in e:e['on_cpu_fraction']=e['on_cpu_ms']/e['frame_ms'];stalls.append(e)
    # Auxiliary loggers interleave independently. Assign each record to the closest
    # Frame stats line; idle FPS provides a tie-break/extra distance signal.
    for kind,records in extras.items():
        assigned=defaultdict(list)
        for e in records:
            def cost(w):
                return abs(e['line']-w['line'])+(20*abs(e['idle_fps']-w['fps']) if kind=='idle' else 0)
            w=min(windows,key=cost)
            if abs(e['line']-w['line'])<=85:assigned[w['index']].append(e)
        for w in windows:
            if w['index'] in assigned:
                e=min(assigned[w['index']],key=lambda e:abs(e['line']-w['line']))
                w[kind+'_line']=e['line'];w[kind+'_distance']=e['line']-w['line']
                w.update({k:v for k,v in e.items() if k!='line'})
    for p in profiles:
        p['active_ms']=sum(p.get(k+'_ms',0) for k in ['depth_only','g_buffer','other_color','compute','transfer','other'])
        w=min(windows,key=lambda w:abs(w['line']-p['line']))
        p['cpu_line']=w['line'];p['cpu_distance']=p['line']-w['line'];p['run']=w['run']
        if abs(p['cpu_distance'])<=70 and ('gpu_distance' not in w or abs(p['cpu_distance'])<abs(w['gpu_distance'])):
            w['gpu_line']=p['line'];w['gpu_distance']=p['cpu_distance']
            for key,val in p.items():
                if isinstance(val,(int,float)) and key not in ['line','cpu_line','cpu_distance','run']:w['gpu_'+key]=val
            w['shader_segments']={}
            for item in p['passes']:
                if 'shader' in item:w['shader_segments'][item['shader']]=w['shader_segments'].get(item['shader'],0)+item['segments']
    for w in windows:
        older=[m for m in memories if m['line']<=w['line']]
        if older:
            m=older[-1];w['memory_line']=m['line'];w['memory_distance']=w['line']-m['line']
            w.update({k:v for k,v in m.items() if k!='line'})
        near=[s for s in stalls if (windows[max(0,w['index']-1)]['line'] if w['index'] else 0)<s['line']<=w['line']]
        w['printed_stalls_pre_window']=len(near)
        if near:w['printed_stall_max_ms']=max(s['frame_ms'] for s in near)
    startup={}
    for n,line in enumerate(lines[:90],1):
        if line.startswith('Installed build: '):
            startup['installed_build']={'line':n,'value':line.removeprefix('Installed build: ')}
        for key,pattern in [('api',r'startup \(Android API (\d+)\)'),('launcher_patch',r'Launcher patch arguments: (.*)'),('guest_cpu',r'^Guest CPU: (FEXCore.*)'),('driver',r'^Vulkan: (.*)'),('swapchain',r'^Swapchain: (.*)'),('workers',r'^GPU: draw preparation workers: (.*)'),('object_motion',r'^Object motion: (.*)'),('gpu_profiling',r'^GPU profile: on (.*)'),('constant_ring',r'^Constant ring: (.*)'),('vblank_display',r'^GPU: vblank (.*)'),('videoout',r'^VideoOut: (.*)'),('patches_applied',r'^Patches applied: (.*)')]:
            m=re.search(pattern,line)
            if m:startup[key]={'line':n,'value':m[1]}
    return {'path':str(path),'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'startup':startup,'windows':windows,'profiles':profiles,'stalls':stalls,'memory':memories,'aux':extras}

FEATURES=['draws','gbuffer_binds','depth_binds','compute_binds','other_graphics_binds']
WEIGHTS=[2,2,1,1,1]

def distance(a,b):
    if not all(k in a and k in b and a[k]>0 and b[k]>0 for k in FEATURES):return math.inf
    return math.sqrt(sum(weight*math.log(a[k]/b[k])**2 for k,weight in zip(FEATURES,WEIGHTS))/sum(WEIGHTS))

def admissible(a,b,limit=1.25,draw_limit=1.15,same_run=True):
    if not a.get('run') or not b.get('run'):return False
    if same_run and a['scene_epoch']!=b['scene_epoch']:return False
    if not math.isfinite(distance(a,b)):return False
    return all(1/(draw_limit if k=='draws' else limit)<=a[k]/b[k]<= (draw_limit if k=='draws' else limit) for k in FEATURES)

def match(old,new,limit=1.25,draw_limit=1.15,same_run=True):
    a=[w for w in old if w.get('run')];b=[w for w in new if w.get('run')]
    # Dummy columns allow unmatched new windows; 100 is invalid and 1 unmatched.
    costs=[[distance(o,n) if admissible(o,n,limit,draw_limit,same_run) else 100 for o in a]+[1]*len(b) for n in b]
    rows,cols=linear_assignment(costs)
    pairs=[]
    for row,col in zip(rows,cols):
        if col>=len(a) or costs[row][col]>=1:continue
        o,n=a[col],b[row]
        pairs.append({'old_line':o['line'],'new_line':n['line'],'distance':costs[row][col],'old_run':o['run'],'new_run':n['run'],'old':o,'new':n})
    return sorted(pairs,key=lambda p:p['new_line'])

def summarize(pairs):
    metrics=FEATURES+['fps','frame_ms_from_fps','median_ms','p99_ms','stddev_ms','worst_ms','bind_ms','bind_textures_ms','bind_buffers_ms','fault_buffer_ms','protect_ms','protect_calls','stream_kib','rejected_count','rejected_kib','blocked_host_copies_pct','blocked_gpu_ticks_pct','blocked_recorder_pct','stage_a_wait_pct','stage_b_busy_pct','guest_wait_ms','submit_to_idle_ms','draw_pipe_ms','gpu_active_ms','gpu_inter_submit_gap_ms','gpu_g_buffer_ms','gpu_thread_est_work_ms','gpu_thread_idle_pct','swap_mib','rss_mib','available_mib','pipe_packet_mb_s','pipe_stream_mb_s','pipe_reused_mb_s','submissions_per_s','vk_submit_us','recorder_asleep_pct']
    metrics += ['fault_lock_requests','fault_lock_contended','fault_lock_wait_ms',
                'decode_extended_hits','decode_extended_misses',
                'region_samples','region_entries_per_lookup','region_overlaps_per_lookup',
                'region_exact_pct','region_aliased_exact_pct',
                'process_on_cpu_ms','process_single_core_pct',
                'stage_a_on_cpu_ms','stage_a_single_core_pct',
                'stage_b_on_cpu_ms','stage_b_single_core_pct']
    metrics += ['image_alias_hits','rt_alias_hits','descriptor_deferred_calls','descriptor_writes',
                'descriptor_kib','descriptor_payloads','descriptor_direct_calls','descriptor_set_calls',
                'descriptor_fallbacks','depth_store_none_passes','depth_sampled_readonly_draws']
    metrics += [key+'_'+suffix for key in ['host_completion','signal_completion']
                for suffix in ['calls','wall_ms','cpu_ms','parks']]
    metrics += ['shadow_draws','shadow_fs_elided','other_depth_draws','other_depth_fs_elided',
                'gbuffer_draws','gbuffer_vrs_draws','other_color_draws','depth_draw_candidates',
                'depth_draw_skipped','graphics_bind_attempts','graphics_bind_candidates',
                'graphics_bind_skipped','graphics_bind_cpu_samples','graphics_bind_cpu_us',
                'texture_set_hits','texture_set_misses','texture_set_generation_misses','texture_set_images',
                'gpu_shadow_atlas_ms','gpu_other_depth_ms','gpu_valid_samples','gpu_discarded_samples',
                'gpu_dropped_marks','gpu_remaining_ms']
    metrics += ['ps_'+hash_+suffix for hash_ in ['455f6cb8','9c0e8998','b572822e','8fb80459']
                for suffix in ['_draws','_vrs_draws']]
    metrics += ['gpu_ps_'+hash_+suffix for hash_ in ['455f6cb8','9c0e8998','b572822e','8fb80459']
                for suffix in ['_ms','_segments']]
    out={}
    for key in metrics:
        valid=[p for p in pairs if key in p['old'] and key in p['new']]
        if not valid:continue
        av=[p['old'][key] for p in valid];bv=[p['new'][key] for p in valid]
        ratios=[b/a for a,b in zip(av,bv) if a!=0]
        out[key]={'n':len(valid),'old_mean':st.mean(av),'new_mean':st.mean(bv),'old_median':st.median(av),'new_median':st.median(bv),'paired_median_delta':st.median([b-a for a,b in zip(av,bv)]),'paired_median_ratio':st.median(ratios) if ratios else None}
    return out

def csvout(path,rows):
    if not rows:return
    keys=list(dict.fromkeys(k for row in rows for k,v in row.items() if not isinstance(v,(dict,list))))
    with path.open('w',newline='') as f:
        w=csv.DictWriter(f,keys,extrasaction='ignore');w.writeheader();w.writerows(rows)

def compare(old_path, new_path, output):
    ROOT=Path(output).resolve();ROOT.mkdir(parents=True,exist_ok=True)
    PATHS={"old":Path(old_path).resolve(),"new":Path(new_path).resolve()}
    logs={key:parse(path) for key,path in PATHS.items()}
    for key,data in logs.items():
        (ROOT/f'{key}_parsed.json').write_text(json.dumps(data,indent=2)+'\n')
        csvout(ROOT/f'{key}_windows.csv',data['windows'])
        csvout(ROOT/f'{key}_stalls.csv',data['stalls'])
    old,new=logs['old']['windows'],logs['new']['windows']
    variants={}
    for label,limit,draw_limit,same_run in [('strict_same_epoch',1.20,1.10,True),('main_same_epoch',1.25,1.15,True),('strict_any_epoch',1.20,1.10,False),('main_any_epoch',1.25,1.15,False),('tight_same_epoch',1.15,1.10,True)]:
        pairs=match(old,new,limit,draw_limit,same_run)
        variants[label]={'constraints':{'class_ratio_max':limit,'draw_ratio_max':draw_limit,'same_scene_epoch':same_run},'pairs':pairs,'summary':summarize(pairs),'epoch_summaries':{str(epoch):summarize([p for p in pairs if p['new']['scene_epoch']==epoch]) for epoch in (1,2)}}
        csvout(ROOT/f'{label}_pairs.csv',[{'distance':p['distance'],**{'old_'+k:v for k,v in p['old'].items() if k!='shader_segments'},**{'new_'+k:v for k,v in p['new'].items() if k!='shader_segments'}} for p in pairs])
        print(label,'pairs',len(pairs))
        for key in ['fps','median_ms','p99_ms','stddev_ms','worst_ms','guest_wait_ms','stage_a_wait_pct','gpu_inter_submit_gap_ms','fault_buffer_ms','stream_kib']:
            if key in variants[label]['summary']:
                d=variants[label]['summary'][key];print(f"  {key:28s} {d['old_median']:9.3f} -> {d['new_median']:9.3f} paired ratio {d['paired_median_ratio']}")

    # Per-new nearest choices retain alternative evidence, explicitly WITH replacement.
    nearest=[]
    for n in new:
        if not n['run']:continue
        candidates=sorted([o for o in old if admissible(o,n,1.25,1.15,False)],key=lambda o:distance(o,n))[:3]
        nearest.append({'new_line':n['line'],'new_run':n['run'],'candidates':[{'old_line':o['line'],'old_run':o['run'],'distance':distance(o,n),**{k:o[k] for k in FEATURES+['fps','p99_ms','stddev_ms','worst_ms']}} for o in candidates]})
    (ROOT/'matching.json').write_text(json.dumps({'features':FEATURES,'method':'Global minimum-cost one-to-one assignment using workload only, dummy unmatched nodes. Only >=1000-draw windows are candidates; same_epoch groups independently detected scene blocks separated by a <500-draw transition. No FPS/timing/outcome in distance.','variants':variants,'nearest_three_with_replacement':nearest},indent=2)+'\n')
    print('NEW windows overview')
    for n in new:
        if not n['run']:continue
        print(n['line'], 'run',n['run'],'draws',n['draws'],'binds',*[round(n.get(k,0),1) for k in FEATURES[1:]],'fps',n['fps'],'p99',n.get('p99_ms'),'guestwait',n.get('guest_wait_ms'),'pipeA',n.get('stage_a_wait_pct'),'stream',n.get('stream_kib'),'fault',n.get('fault_buffer_ms'))

    return variants

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--old",type=Path,required=True,help="reference diagnostic log")
    parser.add_argument("--new",type=Path,required=True,help="candidate diagnostic log")
    parser.add_argument("--output",type=Path,required=True,help="private output directory")
    args=parser.parse_args()
    compare(args.old,args.new,args.output)

if __name__ == "__main__":
    main()
