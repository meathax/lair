"""package.py VERSION [--exe FOLDER] [--out FOLDER]: Lair-vVERSION-Windows-x64.zip from build/release, for players and for RecompLauncher.
Only what is named here goes in: never the game's data, a player's saves or settings. Publishing it is a separate, deliberate step."""
import argparse, json, os, re, sys, zipfile
R = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); P = lambda *a: os.path.join(R, *a)
a = argparse.ArgumentParser(); a.add_argument('version'); a.add_argument('--exe', default=P('build', 'release')); a.add_argument('--out', default=P('build')); a = a.parse_args(); v = a.version.lstrip('v')
if not re.fullmatch(r'\d+\.\d+\.\d+(?:-beta)?', v): sys.exit('VERSION is like 1.0.0 or 0.8.0-beta')
cache = os.path.join(a.exe, 'CMakeCache.txt')
if not os.path.exists(cache) or not re.search(r'^LAIR_DEV:BOOL=OFF\s*$', open(cache, encoding='utf-8').read(), re.M): sys.exit(a.exe + ' is not the form for players: scripts/build.ps1 -Release')
newest = max((os.path.getmtime(os.path.join(d, n)), os.path.join(d, n)) for b in ('port/src', 'port/res', 'port/third_party', 'port/sdk', 'work/lift') for d, _, ns in os.walk(P(b)) for n in ns if n.endswith(('.c', '.cpp', '.h', '.inc', '.rc', '.manifest', '.ico', '.jpg')) and 'tests' not in d)
if newest[0] > os.path.getmtime(os.path.join(a.exe, 'Lair.exe')): sys.exit('Lair.exe is older than %s: scripts/build.ps1 -Release' % newest[1])
files = {'Lair.exe': os.path.join(a.exe, 'Lair.exe'), 'SDL3.dll': os.path.join(a.exe, 'SDL3.dll'), 'recomplauncher.json': P('recomplauncher.json'), 'README.md': P('README.md')}
for base in ('port/sdk', 'port/third_party'):
    for d, _, names in os.walk(P(base)):
        for n in names:
            if re.fullmatch(r'(license|copying)(\.txt|\.lgpl.*)?', n, re.I): files['licenses/%s-%s.txt' % (os.path.basename(d), n.split('.')[0])] = os.path.join(d, n)
# the launcher's settings are those of settings.cpp
rows = {m[0]: m[1:] for m in re.findall(r'^    \{ "(\w+)", (-?\d+), (-?\d+), (-?\d+), (-?\d+), "', open(P('port', 'src', 'settings.cpp'), encoding='utf-8').read(), re.M)}
shown = {}
for s in json.load(open(files['recomplauncher.json'], encoding='utf-8'))['settings']:
    k = s['id']; c = s.get('choices'); l = s.get('slider'); lo = c[0]['set'][k] if c else l['min']; hi = c[-1]['set'][k] if c else l['max']
    shown[k] = (s['defaults'][k], str(lo), str(hi), str(l['step']) if l else rows.get(k, ('',) * 4)[3])
if shown != rows: sys.exit('recomplauncher.json and settings.cpp differ: ' + ', '.join(sorted(k for k in {**rows, **shown} if rows.get(k) != shown.get(k))))
out = os.path.join(a.out, 'Lair-v%s-Windows-x64.zip' % v)
with zipfile.ZipFile(out + '.part', 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for n, f in files.items():
        if n != 'README.md': z.write(f, n); continue
        # its pictures and licences are at the project's page, not in the ZIP
        web = 'https://github.com/%s/' % json.load(open(files['recomplauncher.json'], encoding='utf-8'))['repo']
        t = open(f, encoding='utf-8').read(); t = re.sub(r'(!\[[^\]]*\]\()(?!https?:)', r'\1' + web + 'raw/main/', t); t = re.sub(r'(?<!!)(\[[^\]]*\]\()(?!https?:|#)', r'\1' + web + 'blob/main/', t)
        z.writestr(n, t)
os.replace(out + '.part', out); print('%s  %.1f MB: %s' % (out, os.path.getsize(out) / 1e6, ', '.join(files)))
