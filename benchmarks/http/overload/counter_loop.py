"""Check the arithmetic used by the linked counter. Measure only on hosted Linux."""
import gzip
import hashlib
import itertools
import json
import math
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import time

from compare import read_session

N = 4096
SERVERS = ('aether','go','candidate')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def render(src, ext):
    if ext == 'ae':
        head = '''main() {
    start = atoi(getenv("LOOP_START"))
    limit = atoi(getenv("LOOP_N"))
    add = atoi(getenv("LOOP_ADD"))
    for j in 0..limit {
        value = start + j
        if add == 1 {
'''
        tail = r'''
        }
        print("%d\n", value)
    }
}
'''
        pattern = r'for i in 0\.\.150000 \{\s+value = \(value \* 31 \+ i\) % 65521\s+\}'
    else:
        head = '''package main
import ("fmt"; "os"; "strconv")
func number(name string) int32 {
    i,err := strconv.Atoi(os.Getenv(name))
    if err!=nil { panic(err) }
    return int32(i)
}
func main() {
    start,limit,add := number("LOOP_START"),number("LOOP_N"),number("LOOP_ADD")
    for j:=int32(0); j<limit; j++ {
        value := start+j
        if add == 1 {
'''
        tail = '''
        }
        fmt.Println(value)
    }
}
'''
        pattern = r'for i := int32\(0\); i < 150000; i\+\+ \{\s+value = \(value\*31 \+ i\) % 65521\s+\}'
    matches = re.findall(pattern, src)
    require(len(matches)==1, 'unexpected counter loop')
    return head + '            '+matches[0]+tail


def build(folder,sources,ae,env,exts=('ae','go')):
    folder.mkdir(exist_ok=True)
    for ext in exts:
        source = folder / ('loop.'+ext)
        source.write_text(render(sources[ext],ext),encoding='utf8')
        cmd = [str(ae),'build'] if ext=='ae' else ['go','build']
        binary = folder / ('loop-'+ext+('.exe' if os.name=='nt' else ''))
        args = [str(source),'-o',str(binary)] if ext=='ae' else ['-o',str(binary),str(source)]
        sp.run(cmd+args, check=True,env=env,timeout=120)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def normalized(loop):
    # Preserve register aliases, widths, operands and scheduling. Keep alignment
    # instructions visible in the report but separate from the arithmetic.
    names = {}
    def reg(m):
        s=m[0]
        if s[1].isdigit():
            base=s.rstrip('d')
            width=32 if s.endswith('d') else 64
        else:
            base=s[1:]
            width=32 if s.startswith('e') else 64
        return f'g{names.setdefault(base,len(names))}_{width}'
    result=[]
    for line in loop:
        if re.fullmatch(r'(?:(?:data16|cs) )*nop[lwq]?(?: .*)?',line):
            continue
        result.append(re.sub(r'(?<=%)(?:[re](?:[abcd]x|[sd]i|[bs]p)|r(?:[89]|1[0-5])d?)\b',reg,line))
    return result


def extract(asm):
    matches=[]
    instructions={}
    for line in asm.splitlines():
        if re.match(r'^[0-9a-f]+ <.*>:$',line):
            instructions={}
            continue
        m=re.match(r'^\s*([0-9a-f]+):\s+(.+)$',line)
        if not m:
            continue
        addr=int(m[1],16)
        op=' '.join(m[2].split())
        instructions[addr]=op
        jump=re.fullmatch(r'(j\w+) ([0-9a-f]+)(?: <.*>)?',op)
        if not jump:
            continue
        target=int(jump[2],16)
        if target >= addr or target not in instructions:
            continue
        body=[v for a,v in instructions.items() if target<=a<addr]
        if not body or not re.fullmatch(r'cmp \$0x249f0,%\w+',body[-1]):
            continue
        if not any('$0xfff1,' in v for v in body):
            continue
        raw=body+[jump[1]+' back']
        signature=normalized(raw)
        matches.append(dict(address=hex(target),alignment_mod64=target%64,raw=raw,
                            signature=signature,padding_count=len(raw)-len(signature)))
    require(len(matches)==1, 'missing or ambiguous loop')
    return matches[0]


def inspect(path,name,server):
    if server:
        prefixes=('main.counter',) if name=='go' else ('Counter_handle_Update','_aether_step_Counter')
    else:
        prefixes=('main.main',) if name=='go' else ('main',)
    symbols=sp.check_output(['nm',str(path)],text=True)
    selected={row.split()[-1] for row in symbols.splitlines() if row.split() and
              any(row.split()[-1]==p or row.split()[-1].startswith(p+'.') for p in prefixes)}
    asm='\n'.join(sp.check_output(['objdump','-d','--no-show-raw-insn',
                                   '--disassemble='+sym,str(path)],text=True) for sym in sorted(selected))
    return dict(sha256=digest(path),**extract(asm))


def compare(server,probe):
    require(server['signature']==probe['signature'],'loop instructions differ')


def expected(start,n,steps):
    require(0<start<=65521 and start+n-1<=65521 and 0<n<=N and steps in (0,150000),'invalid input')
    a,b=1,0
    for i in range(steps):
        a,b=a*31%65521,(b*31+i)%65521
    return [str((a*x+b)%65521 if steps else x) for x in range(start,start+n)]


def command(binary,start,n,steps,core):
    target=("\n".join(expected(start,n,steps))+"\n").encode("ascii")
    env=dict(os.environ,LOOP_START=str(start),LOOP_N=str(n),LOOP_ADD=str(1 if steps else 2),
             GOMAXPROCS='1')
    cmd=[str(binary.resolve())]
    if core is not None:
        require(sys.platform=='linux' and os.environ.get('GITHUB_ACTIONS')=='true' and
                os.environ.get('AETHER_RUNNER')=='github-hosted','only hosted Linux CI')
        cmd=['taskset','-c',str(core),*cmd]
    return cmd,env,target


def read_writes(cmd, env, target):
    """Untimed Linux preflight. Leave the child waitable until /proc is read."""
    # At most 64 decimal values and line endings. Even a pipe with a single
    # page can hold the entire expected response before the parent drains it.
    require(len(target) <= 512, "oversized output check")
    with sp.Popen(cmd, stdout=sp.PIPE, stderr=sp.PIPE, env=env) as proc:
        try:
            deadline = time.monotonic() + 10
            flags = os.WEXITED | os.WNOWAIT | os.WNOHANG
            while os.waitid(os.P_PID, proc.pid, flags) is None:
                if time.monotonic() >= deadline:
                    raise TimeoutError("output check did not exit")
                time.sleep(.01)
            raw = Path(f"/proc/{proc.pid}/io").read_text()
            stdout, stderr = proc.communicate(timeout=5)
        except BaseException:
            proc.kill()
            raise
        require(proc.returncode == 0 and stdout == target and not stderr, "wrong results")
    values = dict(line.split(": ", 1) for line in raw.splitlines())
    return {field: int(values[field]) for field in ("syscw", "wchar")}


def check_writes(io, target):
    # These are process totals. Any unrelated writes also make the result
    # inconclusive. Keep the raw counters and stop before timing.
    require(io["syscw"] == target.count(b"\n") and io["wchar"] == len(target),
            "expected one output write per result and no other writes")


def execute(binary,start,n,steps,core=None):
    cmd,env,target=command(binary,start,n,steps,core)
    if core is not None:
        import resource
        before=resource.getrusage(resource.RUSAGE_CHILDREN)
        t=time.monotonic_ns()
    proc=sp.run(cmd,capture_output=True,env=env,timeout=60,check=True)
    if core is not None:
        elapsed=time.monotonic_ns()-t
        after=resource.getrusage(resource.RUSAGE_CHILDREN)
    require(proc.stdout==target and not proc.stderr,'wrong results')
    if core is not None:
        user = after.ru_utime - before.ru_utime
        system = after.ru_stime - before.ru_stime
        # A control may run below the accounting resolution. Never form
        # a ratio using it as a denominator or discard a rounded zero.
        require(elapsed > 0 and math.isfinite(user + system) and user >= 0 and system >= 0
                and (steps == 0 or user + system > 0), 'invalid process accounting')
        return dict(start=start,count=n,steps=steps,wall_ns=elapsed,
                    user_s=user,system_s=system,
                    output_bytes=len(proc.stdout),output_sha256=hashlib.sha256(proc.stdout).hexdigest())


def schedule():
    for i,order in enumerate(itertools.permutations(SERVERS)):
        for steps in ((0,150000) if i%2==0 else (150000,0)):
            for server in order:
                yield i+1,server,steps


def verify(folder,servers):
    hashes={k:digest(v) for k,v in servers.items()}
    return verify_traces(folder, hashes)


def verify_traces(folder, hashes):
    configs=[]
    seen=set()
    for filename,steps in [('run',150000),('increment',0)]:
        path=folder/(filename+'.json.gz')
        with gzip.open(path) as f:
            d=json.load(f)
        require(d['binaries']==hashes and d['steps']==steps,'trace binary or work mismatch')
        require(d['os']=='Linux' and d.get('dispatch','threaded')=='threaded' and
                d['clients']==16 and d['waves']>=300 and
                len(set(d['cpus']))==len(set(d['client_cpus']))==2 and
                not set(d['cpus']).intersection(d['client_cpus']),'trace configuration')
        cfg={k:d[k] for k in ('cpus','client_cpus','initial_workers','waves','binaries')}
        del d
        _, rounds=read_session(path, seen, set())
        configs.append((cfg, rounds))
    require(configs[0]==configs[1],'inconsistent controls')
    cfg, rounds=configs[0]
    diagnostics=folder/'diagnostics'
    require(json.loads((diagnostics/'config.json').read_text())==cfg, 'profile mismatch')
    return dict(cfg, rounds=rounds)


def measure(folder,servers,probes):
    cfg=verify(folder,servers)
    core=min(cfg['cpus'])
    require(set(cfg['cpus']+cfg['client_cpus'])<=os.sched_getaffinity(0),'missing CPUs')
    report=dict(config=cfg,core=core,loops={},output_checks=[],samples=[],complete=False)
    path=folder/'loop-diagnostic.json'
    require(not path.exists(),'existing report')
    def save():
        pending=path.with_suffix('.tmp')
        pending.write_text(json.dumps(report,indent=2,allow_nan=False))
        pending.replace(path)
    for name in SERVERS:
        report['loops'][name]=dict(server=inspect(servers[name],name,True),
                                   probe=inspect(probes[name],name,False))
        save()
        linked=report['loops'][name]['server']
        require(linked['sha256']==cfg['binaries'][name], 'server changed since timing')
        saved=extract((folder/'diagnostics'/(name+'.asm')).read_text())
        require(saved=={k:v for k,v in linked.items() if k!='sha256'},'profile instructions differ')
    for info in report['loops'].values():
        compare(**info)
    for name,steps in itertools.product(SERVERS,(0,150000)):
        cmd,env,target=command(probes[name],1,64,steps,core)
        io=read_writes(cmd,env,target)
        report['output_checks'].append(dict(server=name,steps=steps,count=64,
                                            expected_bytes=len(target),**io))
        save()
        check_writes(io,target)
    for i,name,steps in schedule():
        sample=execute(probes[name],1,N,steps,core)
        report['samples'].append(dict(round=i,server=name,**sample))
        save()
    for name,info in report['loops'].items():
        require(digest(probes[name])==info['probe']['sha256'] and
                digest(servers[name])==info['server']['sha256'],'binary changed')
    report['complete']=True
    save()


def main():
    # Build each diagnostic with the corresponding HTTP build, in its own cache.
    action=sys.argv[1]
    base=Path('build/loop-diag')
    base.mkdir(exist_ok=True)
    servers=dict(aether=Path('counter-stock'),candidate=Path('counter-short'),go=Path('counter-go'))
    probes={name:base/name/('loop-go' if name=='go' else 'loop-ae') for name in SERVERS}
    if action=='measure':
        measure(Path('observations'),servers,probes)
    else:
        require(action in SERVERS,'unknown server')
        ext='go' if action=='go' else 'ae'
        source=Path(__file__).with_name('counter.'+ext)
        dest=base/action
        env=dict(os.environ,AETHER_CACHE_DIR=str((dest/'cache').resolve()))
        build(dest,{ext:source.read_text()},Path('build/ae'),env,[ext])


if __name__=='__main__':
    main()
