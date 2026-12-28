"""Create fork-specific Flatpak manifest from the pinned upstream manifest."""
import pathlib,sys,yaml,shlex
src=pathlib.Path(sys.argv[1]); version=sys.argv[2]; commit=sys.argv[3]; tree=sys.argv[4]
app='org.cutwire.Drift.HdrLab'
m=yaml.safe_load((src/'flatpak/org.cutwire.Drift.yml').read_text())
if m['app-id']!='org.cutwire.Drift' or m['command']!='drift':raise ValueError('Unexpected upstream identity')
m['app-id']=app;m['command']='drift-hdrlab'
# Match the installed app, signed release protocol and bundle export explicitly.
m['branch']='stable'
drift=next(x for x in m['modules'] if isinstance(x,dict) and x.get('name')=='drift')
commands=drift['build-commands']
idx=next(i for i,c in enumerate(commands) if c.startswith('cmake -S . -B build '))
commands[idx]+=' -DDRIFT_BUILD_TESTS=ON -DDRIFT_BUILD_TOOLS=ON'
assert any(c=='cmake --install build' for c in commands)
commands+= [
 'rm -f /app/share/applications/org.cutwire.Drift.desktop /app/share/metainfo/org.cutwire.Drift.metainfo.xml /app/share/mime/packages/org.cutwire.Drift.xml',
 'install -Dm755 packaging/hdrlab/launcher /app/bin/drift-hdrlab',
 f'install -Dm644 packaging/hdrlab/{app}.desktop /app/share/applications/{app}.desktop',
 f"sed -e 's/@VERSION@/{version}/g' -e 's/@DATE@/'\"$(date -u +%F)\"'/g' packaging/hdrlab/{app}.metainfo.xml > /app/share/metainfo/{app}.metainfo.xml",
 f'for size in 64 128 256 512; do d=/app/share/icons/hicolor/${{size}}x${{size}}/apps; mv "$d/org.cutwire.Drift.png" "$d/{app}.png"; done',
 'mkdir -p /app/share/hdrlab',
 f"printf 'version=%s\\nsource_tree=%s\\nsource_commit=%s\\n' {shlex.quote(version)} {tree} {commit} > /app/share/hdrlab/release-info",
 'install -Dm644 LICENSE /app/share/hdrlab/LICENSE',
]
for s in drift['sources']:
 if s.get('type')=='dir':
  s.setdefault('skip',[]).extend(['.git','.flatpak-builder','drift-addons','.ort','build-rc2'])
(src/'flatpak/org.cutwire.Drift.HdrLab.yml').write_text(yaml.safe_dump(m,sort_keys=False,width=140))
