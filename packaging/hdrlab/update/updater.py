#!/usr/bin/env python3
"""Signed, fail-closed HDR Lab updater. No checkout, SDK, or recompilation on this PC."""
import argparse, ctypes, struct, fcntl, hashlib, json, os, pathlib, re, shutil, subprocess, tempfile, time, urllib.request

HOME=pathlib.Path.home()
ROOT=HOME/'.local/share/drift-hdrlab'
APP='org.cutwire.Drift.HdrLab'
REF=f'app/{APP}/x86_64/stable'
REPO='BrunoYDev/Drift'
CHANNEL=ROOT/'channel'
REMOTE='hdrlab-local'
KEY=ROOT/'keys/release.gpg'
FINGERPRINT=(ROOT/'keys/fingerprint').read_text().strip()
ASSET='Drift.HdrLab-x86_64.flatpak'
STATE=ROOT/'installed.json'
MAX_BUNDLE=2_000_000_000
ENV=os.environ.copy()
ENV.pop('FLATPAK_USER_DIR',None)

def run(*args, env=ENV, timeout=240, capture=True):
    p=subprocess.run(args,env=env,timeout=timeout,check=False,text=True,stdout=subprocess.PIPE if capture else None,stderr=subprocess.PIPE if capture else None)
    if p.returncode:raise RuntimeError(f'{args[0]} {args[1]} exited {p.returncode}: {str(p.stderr or p.stdout)[-2000:]}')
    return p.stdout.strip() if capture else ''

def init_repo(path):
    import gi
    gi.require_version('OSTree','1.0')
    from gi.repository import OSTree,Gio
    repo=OSTree.Repo.new(Gio.File.new_for_path(str(path)))
    repo.create(OSTree.RepoMode.ARCHIVE,None)

def digest(p):
    with p.open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()

def atomic_json(path,value):
    tmp=path.with_suffix('.tmp')
    tmp.write_text(json.dumps(value,sort_keys=True,indent=2)+'\n')
    os.chmod(tmp,0o600);tmp.replace(path)

def download(url,dest,limit):
    req=urllib.request.Request(url,headers={'User-Agent':'Drift-HdrLab-Updater/1','Accept':'application/octet-stream'})
    with urllib.request.urlopen(req,timeout=45) as src,dest.open('wb') as dst:
        if not src.geturl().startswith('https://'):raise RuntimeError('HTTPS required')
        count=0
        while chunk:=src.read(1024*1024):
            count+=len(chunk)
            if count>limit:raise RuntimeError('Download exceeds signed size limit')
            dst.write(chunk)
    return count

def latest():
    req=urllib.request.Request(f'https://api.github.com/repos/{REPO}/releases?per_page=30',headers={'User-Agent':'Drift-HdrLab-Updater/1','Accept':'application/vnd.github+json'})
    with urllib.request.urlopen(req,timeout=30) as response:
        releases=json.loads(response.read(4*1024*1024))
    releases=[x for x in releases if not x['draft'] and not x['prerelease'] and re.fullmatch(r'hdrlab-dist-[0-9]{6}',x['tag_name'])]
    if not releases:raise RuntimeError('No signed distribution release')
    return max(x['tag_name'] for x in releases)

def signed_manifest(tag,tmp):
    base=f'https://github.com/{REPO}/releases/download/{tag}'
    p=tmp/'manifest.json';sig=tmp/'manifest.json.asc'
    download(base+'/manifest.json',p,65536);download(base+'/manifest.json.asc',sig,16384)
    status=run('gpgv','--status-fd','1','--keyring',str(KEY),str(sig),str(p))
    if not any(line.startswith('[GNUPG:] VALIDSIG '+FINGERPRINT+' ') for line in status.splitlines()):
        raise RuntimeError('Manifest signer is not the pinned release key')
    m=json.loads(p.read_text())
    if m.get('schema')!=1 or m.get('app_id')!=APP or m.get('ref')!=REF or m.get('bundle')!=ASSET or m.get('release_tag')!=tag or m.get('signing_fingerprint')!=FINGERPRINT:
        raise RuntimeError('Unexpected signed manifest identity')
    if type(m.get('sequence')) is not int or m['sequence']!=int(tag.rsplit('-',1)[-1]) or not 1<=m['sequence']<=999999:
        raise RuntimeError('Invalid release sequence')
    if type(m.get('bundle_size')) is not int or not 0<m['bundle_size']<=MAX_BUNDLE:
        raise RuntimeError('Invalid signed bundle size')
    for k,n in [('bundle_sha256',64),('binary_sha256',64),('ostree_commit',64),('source_commit',40)]:
        if not re.fullmatch('[a-f0-9]{%d}'%n,m.get(k,'')):raise RuntimeError('Invalid '+k)
    if not re.fullmatch(r'[0-9A-Za-z.-]{1,80}',m.get('version','')) or not m.get('validation'):
        raise RuntimeError('Invalid version or validation receipt')
    return m,base

def installed(env=ENV):
    return run('flatpak','info','--user','--show-commit',APP,env=env)

def binary_check(m,env=ENV):
    out=run('flatpak','run','--user','--unshare=network','--command=sh',APP,'-c','sha256sum /app/bin/drift',env=env)
    if out.split()[0]!=m['binary_sha256']:raise RuntimeError('Installed binary SHA256 differs from signed manifest')

def running():
    return APP in run('flatpak','ps','--columns=application').splitlines()

def rpc_probe(env,tmp):
    # Tiny synthetic five-frame 10-bit fixture; no private user media or settings.
    profile=HOME/'.var/app'/APP/'data'
    with tempfile.TemporaryDirectory(prefix='update-probe-',dir=profile) as td:
        state=pathlib.Path(td)
        for sub in ('config','data','cache','mcp-sessions'):(state/sub).mkdir()
        fixture=state/'fixture-hdr.mp4';shutil.copyfile(ROOT/'probe/fixture-hdr.mp4',fixture)
        project=state/'probe.drift'
        raw=(ROOT/'probe/probe-template.json').read_text().replace('@FIXTURE@',str(fixture)).encode()
        z=ctypes.CDLL('libzstd.so.1')
        z.ZSTD_compressBound.argtypes=[ctypes.c_size_t];z.ZSTD_compressBound.restype=ctypes.c_size_t
        z.ZSTD_compress.argtypes=[ctypes.c_void_p,ctypes.c_size_t,ctypes.c_void_p,ctypes.c_size_t,ctypes.c_int];z.ZSTD_compress.restype=ctypes.c_size_t
        z.ZSTD_isError.argtypes=[ctypes.c_size_t];z.ZSTD_isError.restype=ctypes.c_uint
        buf=ctypes.create_string_buffer(z.ZSTD_compressBound(len(raw)))
        n=z.ZSTD_compress(buf,len(buf),raw,len(raw),3)
        if z.ZSTD_isError(n):raise RuntimeError('Probe bundle compression failed')
        project.write_bytes(b'DRIFTPRJ'+struct.pack('<III',1,n,len(raw))+hashlib.sha256(raw).digest()+buf.raw[:n])
        output=state/'proof-hdr.mp4'
        args=['flatpak','run','--user','--socket=x11','--unshare=network','--env=QT_QPA_PLATFORM=xcb','--env=DRIFT_REQUIRE_REAL_GPU=1']
        args += [f'--env=XDG_{k.upper()}_HOME={state}/{k}' for k in ('config','data','cache')]
        args += [f'--env=DRIFT_MCP_SESSION_DIR={state}/mcp-sessions',APP,'--headless']
        with (tmp/'probe-stderr.log').open('w') as err:
            p=subprocess.Popen(args,env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=err,text=True,bufsize=1)
            seq=0
            def rpc(method,params=None):
                nonlocal seq
                seq+=1;p.stdin.write(json.dumps({'jsonrpc':'2.0','id':seq,'method':method,'params':params or {}})+'\n');p.stdin.flush()
                while True:
                    line=p.stdout.readline()
                    if not line:raise RuntimeError('Candidate MCP exited')
                    r=json.loads(line)
                    if r.get('id')==seq:break
                if 'error' in r:raise RuntimeError(str(r['error']))
                return r['result']
            def call(name,args=None):
                r=rpc('tools/call',{'name':name,'arguments':args or {}})
                d=json.loads(next(c['text'] for c in r['content'] if c['type']=='text'))
                if r.get('isError') or d.get('ok') is False or d.get('error'):raise RuntimeError(name+':'+str(d))
                return d
            try:
                rpc('initialize');call('load_project',{'path':str(project)})
                if call('validate_project')['n']!=0:raise RuntimeError('Legacy HDR project validation failed')
                if not call('export_video',{'path':str(output),'video':'h265_nvenc','audio':'aac','height':256,'fps':25,'rate':'crf','crf':18,'preset':'p4','bakes':'none','in':0,'out':0.2})['started']:raise RuntimeError('NVENC did not start')
                deadline=time.monotonic()+120
                while call('export_status').get('busy'):
                    if time.monotonic()>deadline:raise RuntimeError('NVENC timeout')
                    time.sleep(.5)
                s=json.loads(run('ffprobe','-v','error','-select_streams','v:0','-show_entries','stream=profile,pix_fmt,color_space,color_transfer,color_primaries,nb_frames','-of','json',str(output)))['streams'][0]
                if (s['profile'],s['pix_fmt'],s['color_space'],s['color_transfer'],s['color_primaries'],int(s['nb_frames']))!=('Main 10','yuv420p10le','bt2020nc','smpte2084','bt2020',5):raise RuntimeError('GPU HDR proof failed: '+str(s))
                run('ffmpeg','-v','error','-xerror','-i',str(output),'-map','0:v:0','-f','null','-')
            finally:
                p.stdin.close()
                try:p.wait(timeout=10)
                except subprocess.TimeoutExpired:p.kill();p.wait()
        print('GPU_PROBE_PASS five frames, HEVC Main10, PQ/BT2020',flush=True)

def candidate(m,base,tmp):
    bundle=tmp/ASSET
    n=download(base+'/'+ASSET,bundle,m['bundle_size'])
    if n!=m['bundle_size'] or digest(bundle)!=m['bundle_sha256']:raise RuntimeError('Bundle SHA256/size mismatch')
    repo=tmp/'candidate-repo';init_repo(repo)
    run('flatpak','build-import-bundle','--update-appstream',str(repo),str(bundle),timeout=300)
    if (repo/'refs/heads'/REF).read_text().strip()!=m['ostree_commit']:raise RuntimeError('OSTree commit mismatch')
    env=ENV.copy();env['FLATPAK_USER_DIR']=str(tmp/'flatpak-user')
    run('flatpak','remote-add','--user','--no-gpg-verify','candidate',repo.as_uri(),env=env)
    run('flatpak','install','--user','-y','--no-deps','--no-related','candidate',REF,env=env,timeout=300)
    if installed(env)!=m['ostree_commit']:raise RuntimeError('Isolated installation commit mismatch')
    binary_check(m,env);rpc_probe(env,tmp)
    print('SIGNED_PACKAGE_VALIDATED',m['version'],flush=True)
    return repo

def backup_profile(old):
    profile=HOME/'.var/app'/APP
    backup=ROOT/'profile-backups'/old;backup.mkdir(parents=True,exist_ok=True)
    for rel in ('config','data/CutWire Drift'):
        src=profile/rel
        if src.exists():
            dest=backup/rel;dest.mkdir(parents=True,exist_ok=True)
            run('rsync','-a',str(src)+'/',str(dest)+'/',timeout=300)
    return backup

def promote(m,repo,tmp,previous):
    old=installed()
    if running():print('App open; update postponed',flush=True);return
    if (CHANNEL/'refs/heads'/REF).read_text().strip()!=old:raise RuntimeError('Local channel does not match installed release')
    backup_profile(old)
    old_bundle=tmp/'rollback.flatpak';rollback_repo=tmp/'rollback-repo';init_repo(rollback_repo)
    run('flatpak','build-bundle',str(CHANNEL),str(old_bundle),APP,'stable','--arch=x86_64',timeout=300)
    run('flatpak','build-import-bundle',str(rollback_repo),str(old_bundle),timeout=300)
    if (rollback_repo/'refs/heads'/REF).read_text().strip()!=old:raise RuntimeError('Cannot verify rollback bundle')
    if running():print('App open; update postponed',flush=True);return
    try:
        run('flatpak','build-commit-from',f'--src-repo={repo}',f'--src-ref={REF}','--update-appstream',str(CHANNEL),REF,timeout=300)
        new=(CHANNEL/'refs/heads'/REF).read_text().strip()
        run('flatpak','update','--user','-y','--no-deps','--no-related',APP,timeout=300)
        if installed()!=new:raise RuntimeError('Updated ref differs from installed ref')
        binary_check(m)
    except Exception:
        run('flatpak','build-commit-from',f'--src-repo={rollback_repo}',f'--src-ref={REF}','--update-appstream',str(CHANNEL),REF,timeout=300)
        run('flatpak','update','--user','-y','--no-deps','--no-related',APP,timeout=300)
        binary_check(previous)
        previous['installed_commit']=installed();atomic_json(STATE,previous)
        raise
    m['installed_commit']=new;atomic_json(STATE,m)
    print('UPDATED',m['version'],flush=True)
    if shutil.which('notify-send'):subprocess.run(['notify-send','Drift HDR Lab','Atualizado para '+m['version']],check=False)

def main():
    p=argparse.ArgumentParser();p.add_argument('--bootstrap',action='store_true');p.add_argument('--verify-only',action='store_true');args=p.parse_args()
    ROOT.mkdir(parents=True,exist_ok=True)
    with (ROOT/'update.lock').open('w') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        with tempfile.TemporaryDirectory(prefix='update-',dir=ROOT) as path:
            tmp=pathlib.Path(path)
            tag=latest();m,base=signed_manifest(tag,tmp)
            previous=json.loads(STATE.read_text()) if STATE.exists() else None
            if previous and m['sequence']<previous['sequence']:raise RuntimeError('Signed release rollback/replay blocked')
            if previous and m['sequence']==previous['sequence'] and m['bundle_sha256']!=previous['bundle_sha256']:raise RuntimeError('Release sequence reused')
            if args.bootstrap:
                if previous:raise RuntimeError('Already bootstrapped')
                if installed()!=m['ostree_commit']:raise RuntimeError('Installed release differs from signed seed')
                binary_check(m);candidate(m,base,tmp)
                m['installed_commit']=installed();atomic_json(STATE,m);print('BOOTSTRAP_PASS',flush=True);return
            if not previous:raise RuntimeError('Missing trusted bootstrap state')
            if installed()!=previous['installed_commit']:raise RuntimeError('Installed ref changed outside updater; manual review required')
            if m['sequence']==previous['sequence'] and not args.verify_only:print('CURRENT',m['version']);return
            if running():print('App open; update postponed');return
            repo=candidate(m,base,tmp)
            if args.verify_only:print('VERIFY_ONLY_PASS');return
            promote(m,repo,tmp,previous)

if __name__=='__main__':
    main()
