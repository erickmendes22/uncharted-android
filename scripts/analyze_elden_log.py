#!/usr/bin/env python3
"""Reproduce aggregate diagnostics, with sampled GPU and nested CPU costs separated."""
import argparse
import csv
import hashlib
import json
import math
import re
import statistics as st
from collections import defaultdict
from pathlib import Path

arguments = argparse.ArgumentParser(description=__doc__)
arguments.add_argument('--log', type=Path, required=True)
arguments.add_argument('--output', type=Path, required=True)
args = arguments.parse_args()
ROOT = args.output
ROOT.mkdir(parents=True, exist_ok=True)
SOURCE = args.log
TEXT = SOURCE.read_text()
LINES = TEXT.splitlines()

def phase(line):
    # The line cutoffs identify workload windows in the 2026-12-10 capture only.
    # These labels infer workload, not a confirmed in-game camera or UI state.
    if line < 416: return 'startup'
    if line < 674: return 'menu_inferred'
    if line < 919: return 'loading_transition_inferred'
    if line < 1098: return 'scene_warmup'
    if line < 2335: return 'scene_a'
    if line < 3816: return 'lighter_scene'
    if line < 5431: return 'scene_b'
    if line < 6134: return 'heavy_scene'
    return 'final_scene'

def fields(regex, text, names, output, casts=None):
    m = re.search(regex, text)
    if m:
        for i, name in enumerate(names):
            output[name] = (casts[i] if casts else float)(m[i+1])

starts = [i for i,s in enumerate(LINES) if s.startswith('Frame stats:')]
windows=[]
for k,start in enumerate(starts):
    end = starts[k+1] if k+1 < len(starts) else len(LINES)
    text='\n'.join(LINES[start:end])
    out={'window':k+1, 'line':start+1, 'phase':phase(start+1)}
    fields(r'Frame stats: ([\d.]+) FPS, worst frame ([\d.]+) ms .*?; (\d+) shader/pipeline compiles, ([\d.]+) ms; (\d+) recorder syncs; (\d+) write faults/s', text, ['fps','worst_ms','compiles','compile_ms','syncs','write_faults_per_s'],out)
    fields(r'GPU thread ([\d.]+) us/draw, (\d+) draws/frame, idle ([\d.]+)%; blocked: recorder ([\d.]+)%, host copies ([\d.]+)% .*?copy threads ([\d.]+)%, GPU ticks ([\d.]+)%',text,['gpu_thread_us_per_draw','draws_per_frame','gpu_thread_idle_percent','blocked_recorder_percent','blocked_host_copies_percent','blocked_copy_threads_percent','blocked_gpu_ticks_percent'],out)
    fields(r'Elden costs per presented frame \(thread-ms, nested\): protect ([\d.]+) \(([\d.]+) calls\), write fault ([\d.]+), read fault ([\d.]+), resident ([\d.]+) \(allocate ([\d.]+)\), refresh ([\d.]+), bind ([\d.]+) \(buffers ([\d.]+), textures ([\d.]+)\)', text,['protect_ms','protect_calls','write_fault_ms','read_fault_ms','resident_ms','allocate_ms','refresh_ms','bind_ms','bind_buffers_ms','bind_textures_ms'],out)
    fields(r'Elden work per presented frame: residency ([\d.]+) requests -> ([\d.]+) allocs, ([\d.]+) KiB bound; image cache ([\d.]+) hits / ([\d.]+) misses; scatter ([\d.]+) ranges, ([\d.]+) saved, ([\d.]+) candidates / ([\d.]+) eligible; scene stream ([\d.]+) KiB; midframe flush ([\d.]+)',text,['residency_requests','residency_allocs','residency_bound_kib','image_hits','image_misses','scatter_ranges','scatter_saved','scatter_candidates','scatter_eligible','scene_stream_kib','midframe_flushes'],out)
    fields(r'Elden fault split .*?: drain ([\d.]+) buffer ([\d.]+) texture ([\d.]+); combined windows ([\d.]+); T# decode hits ([\d.]+) misses ([\d.]+)', text,['fault_drain_ms','fault_buffer_ms','fault_texture_ms','fault_combined_windows','decode_hits','decode_misses'],out)
    for kind,key in [('compute','compute'),('depth-only','depth'),('G-buffer','gbuffer'),('other graphics','other_graphics')]:
        fields(r'CPU load '+kind+r': ([\d.]+) thread-ms/frame, ([\d.]+) binds/frame',text,[key+'_bind_ms',key+'_binds'],out)
    fields(r'Frame pacing: median ([\d.]+) ms, stddev ([\d.]+) ms, p99 ([\d.]+) ms, (\d+) frames over 1.5x median',text,['frame_median_ms','frame_stddev_ms','frame_p99_ms','slow_frames'],out)
    fields(r'Elden G-buffer stream budget: ([\d.]+) dirty candidates/frame rejected, ([\d.]+) KiB/frame',text,['stream_rejected_count','stream_rejected_kib'],out)
    # Break diagnostics can be interleaved by another thread; restrict each field.
    for name in ['state','submit','profile','transfer','barrier','other']:
        fields(r'(?:Render breaks/frame: |\s)'+name+r'=([\d.]+)',text,['render_break_'+name],out)
    if out.get('image_hits',0)+out.get('image_misses',0):
        out['image_hit_rate']=out['image_hits']/(out['image_hits']+out['image_misses'])
    if out.get('decode_hits',0)+out.get('decode_misses',0):
        out['decode_hit_rate']=out['decode_hits']/(out['decode_hits']+out['decode_misses'])
    if out.get('bind_ms',0):
        out['textures_share_bind']=out['bind_textures_ms']/out['bind_ms']
    windows.append(out)

profiles=[]
current=None
for lineno,text in enumerate(LINES,1):
    m=re.search(r'^GPU profile: ([\d.]+) ms/sampled display interval over (\d+) samples',text)
    if m:
        current={'line':lineno,'phase':phase(lineno),'interval_ms':float(m[1]),'samples':int(m[2]),'passes':[]}
        profiles.append(current)
    if current is None: continue
    m=re.search(r'^GPU load (.*?): ([\d.]+) ms/sample, ([\d.]+) segments/sample',text)
    if m:
        key=m[1].replace(' ','_').replace('-','_')
        current[key+'_ms']=float(m[2]);current[key+'_segments']=float(m[3])
    m=re.search(r'^\s+([\d.]+) ms/frame\s+([\d.]+)/frame\s+(.*)',text)
    if m:
        desc=m[3]
        item={'line':lineno,'ms':float(m[1]),'segments':float(m[2]),'description':desc}
        shader=re.search(r'(?:ps|cs) ([0-9a-f]{16})',desc)
        if shader: item['shader']=shader[1][-8:];item['kind']='compute' if 'dispatch cs' in desc else 'graphics'
        current['passes'].append(item)

def quantile(vals,p):
    vals=sorted(vals); pos=(len(vals)-1)*p;i=int(pos);f=pos-i
    return vals[i]*(1-f)+vals[min(i+1,len(vals)-1)]*f

def summary(rows,weight=None):
    out={}
    keys=sorted({k for r in rows for k,v in r.items() if isinstance(v,(int,float)) and k not in ['line','window']})
    for key in keys:
        vals=[r[key] for r in rows if key in r]
        weighted= [(r[key],r.get(weight,1) if weight else 1) for r in rows if key in r]
        out[key]={'n':len(vals),'mean':st.mean(vals),'median':st.median(vals),'p90':quantile(vals,.9),'p95':quantile(vals,.95),'min':min(vals),'max':max(vals),'weighted_mean':sum(v*w for v,w in weighted)/sum(w for _,w in weighted)}
    return out

steady=[r for r in windows if r['line']>=1098]
heavy=[r for r in windows if r['phase']=='heavy_scene']
steady_profiles=[r for r in profiles if r['line']>=1098]

def corr(a,b,rows=steady):
    pairs=[(r[a],r[b]) for r in rows if a in r and b in r]
    if len(pairs)<2: return None
    return st.correlation([p[0] for p in pairs],[p[1] for p in pairs])

shader_totals=defaultdict(lambda:{'sample_ms':0.,'sample_segments':0.,'appearances':0,'max_ms':0.,'max_line':0})
for p in steady_profiles:
    per=defaultdict(lambda:[0.,0.])
    for item in p['passes']:
        if 'shader' not in item:continue
        key=(item['kind'],item['shader'])
        per[key][0]+=item['ms'];per[key][1]+=item['segments']
    for key,(ms,segments) in per.items():
        d=shader_totals[key];d['sample_ms']+=ms*p['samples'];d['sample_segments']+=segments*p['samples'];d['appearances']+=1
        if ms>d['max_ms']:d['max_ms']=ms;d['max_line']=p['line']
total_samples=sum(p['samples'] for p in steady_profiles)
shader_rows=[]
for (kind,shader),d in shader_totals.items():
    shader_rows.append({'kind':kind,'shader':shader,'mean_lower_bound_ms':d['sample_ms']/total_samples,'segments_lower_bound':d['sample_segments']/total_samples,**d})
shader_rows.sort(key=lambda s:s['mean_lower_bound_ms'],reverse=True)

memories=[]
for lineno,text in enumerate(LINES,1):
    if not text.startswith('Memory:'):continue
    item={'line':lineno,'phase':phase(lineno)}
    fields(r'Memory: (\d+) mappings, RSS (\d+) MiB, swap (\d+) MiB, system available (\d+) MiB; GPU (\d+) MiB: VMA (\d+) \(used (\d+); images (\d+) in (\d+)\), buffer arenas (\d+) in (\d+) allocations; host protects (\d+)/s',text,['mappings','rss_mib','swap_mib','available_mib','gpu_mib','vma_mib','vma_used_mib','images_mib','images_count','arena_mib','arena_allocs','protects_per_s'],item)
    memories.append(item)

buffers=[]
for lineno,text in enumerate(LINES,1):
    m=re.search(r'^\s+(0x[0-9a-f]+):\s+(\d+) copies\s+([\d.]+) MB,\s+(\d+) arena\s+([\d.]+) MB bound,\s+([\d.]+) MB uploads',text)
    if not m:continue
    buffers.append({'line':lineno,'phase':phase(lineno),'region':m[1],'copies_per_s':int(m[2]),'copies_mb_per_s':float(m[3]),'arena_binds_per_s':int(m[4]),'bound_mb_per_s':float(m[5]),'uploads_mb_per_s':float(m[6])})
buffer_summary={r:summary([b for b in buffers if b['region']==r and b['line']>=1098]) for r in sorted({b['region'] for b in buffers})}

result={
    'source':str(SOURCE),'sha256':hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
    'window_count':len(windows),'steady_window_count':len(steady),'gpu_profile_count':len(profiles),'steady_gpu_samples':total_samples,
    'method':{'cpu_weighting':'Per-window arithmetic statistics; weighted_mean weights by FPS because windows are ~5 s. thread-ms nested costs must not be summed.','gpu_weighting':'weighted_mean weights by samples. GPU timing includes inter-submit idle. Labels represent segments, not draws. Pass output is top-N, hence per-shader averages are lower bounds.','phase_inference':'No explicit scene markers. Phases inferred from draw counts and sequence. Line-based pairing of CPU and GPU telemetry is not exact.'},
    'all_cpu':summary(windows,'fps'),'steady_cpu':summary(steady,'fps'),'heavy_cpu':summary(heavy,'fps'),
    'steady_gpu':summary(steady_profiles,'samples'),'heavy_gpu':summary([r for r in profiles if r['phase']=='heavy_scene'],'samples'),
    'phases':{p:{'cpu':summary([r for r in windows if r['phase']==p],'fps'),'gpu':summary([r for r in profiles if r['phase']==p],'samples')} for p in dict.fromkeys(r['phase'] for r in windows)},
    'correlations_cpu':{f'{a} vs {b}':corr(a,b) for a,b in [('fps','draws_per_frame'),('fps','bind_ms'),('fps','write_fault_ms'),('fps','bind_textures_ms'),('draws_per_frame','bind_ms'),('draws_per_frame','image_misses'),('protect_calls','write_fault_ms'),('stream_rejected_kib','write_fault_ms')]},
    'shaders_topn_lower_bounds':shader_rows,'memory':memories,'buffer_regions':buffer_summary,
}

def write_csv(path,rows):
    keys=list(dict.fromkeys(k for row in rows for k in row if k!='passes'))
    with path.open('w',newline='') as f:
        writer=csv.DictWriter(f,keys,extrasaction='ignore');writer.writeheader();writer.writerows(rows)

write_csv(ROOT/'cpu_windows.csv',windows)
write_csv(ROOT/'gpu_profiles.csv',profiles)
write_csv(ROOT/'gpu_shader_lower_bounds.csv',shader_rows)
write_csv(ROOT/'buffer_regions.csv',buffers)
(ROOT/'log_metrics.json').write_text(json.dumps(result,indent=2,ensure_ascii=False)+'\n')
(ROOT/'parsed_windows.json').write_text(json.dumps({'cpu':windows,'gpu':profiles},indent=2)+'\n')

workload={
    'notes':['These are per-frame work counts inferred from telemetry, not captured draw or resource traces.','Choose the actual production algorithm and preserve correctness. Timing a model is not a device FPS prediction.','Validate hashes/output equality and invalidation/alias/generation cases for cache changes.','GPU VRS requires a physical Vulkan GPU supporting fragment shading rate; a CPU microbenchmark cannot validate visual quality or GPU speedup.'],
    'steady_median':{k:v['median'] for k,v in result['steady_cpu'].items()},
    'steady_p90':{k:v['p90'] for k,v in result['steady_cpu'].items()},
    'heavy_median':{k:v['median'] for k,v in result['heavy_cpu'].items()},
    'example_heavy_window': next(r for r in windows if r['line']==5599),
    'resolution':[1024,576], 'shadow_maps':[[4096,4096],[3072,2048]],
    'gbuffer_attachments':['A2B10G10R10UnormPack32','R8G8B8A8Unorm','R8G8B8A8Srgb','optional R8G8Unorm','optional R16G16B16A16Sfloat'],
    'depth_format':'D32SfloatS8Uint',
}
(ROOT/'synthetic_workload.json').write_text(json.dumps(workload,indent=2)+'\n')
print(json.dumps({k:result[k] for k in ['window_count','steady_window_count','gpu_profile_count','steady_gpu_samples','correlations_cpu']},indent=2))
for scope in ['steady_cpu','heavy_cpu','steady_gpu','heavy_gpu']:
    print(scope)
    keys=['fps','draws_per_frame','frame_median_ms','frame_p99_ms','write_fault_ms','fault_buffer_ms','protect_ms','protect_calls','bind_ms','bind_buffers_ms','bind_textures_ms','gbuffer_bind_ms','image_hits','image_misses','image_hit_rate','decode_hit_rate','stream_rejected_kib','stream_rejected_count','interval_ms','inter_submit_gap_ms','G_buffer_ms','other_color_ms','depth_only_ms','compute_ms','transfer_ms']
    for k in keys:
        if k in result[scope]:
            d=result[scope][k];print(f'{k:30s} mean={d["mean"]:9.3f} median={d["median"]:9.3f} p95={d["p95"]:9.3f} weighted={d["weighted_mean"]:9.3f} min={d["min"]:9.3f} max={d["max"]:9.3f}')
print('Top shaders lower bounds',json.dumps(shader_rows[:12],indent=2))
