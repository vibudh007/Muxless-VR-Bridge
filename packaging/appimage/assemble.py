#!/usr/bin/env python3
from pathlib import Path
import shutil,json,hashlib,urllib.request,os,subprocess,tempfile
root=Path(__file__).resolve().parents[2]; version=(root/'VERSION').read_text().strip()
assert ('#define MUXLESS_VR_BRIDGE_VERSION \"'+version+'\"') in (root/'userspace/version.hpp').read_text(), 'VERSION/header mismatch'
dist=root/'dist';dist.mkdir(parents=True,exist_ok=True)
staging=tempfile.TemporaryDirectory(dir=dist)
app=Path(staging.name)/'Muxless-VR-Bridge.AppDir';(app/'usr/bin').mkdir(parents=True);(app/'usr/lib').mkdir()
for name in ['wmr-gpu-bridge','muxless-vr-bridge-manager','muxless-vr-bridge-probe','muxless-vr-profile']:
 shutil.copy2(root/'build-portable'/name,app/'usr/bin'/name)
for library in ['libmuxless_vr_bridge.so', 'libsteamvr_runtime_patches.so']:
 shutil.copy2(root/'build-portable'/library,app/'usr/lib'/library)
driver=app/'usr/lib/steamvr-driver';driver.mkdir()
shutil.copy2(root/'build-portable/driver_muxless_steamvr_patches.so',driver/'driver_muxless_steamvr_patches.so')
shutil.copy2(root/'patches/steamvr/vrserver-driver/driver.vrdrivermanifest',driver/'driver.vrdrivermanifest')
for name in ['AppRun','muxless-vr-bridge.desktop','muxless-vr-bridge.png']:shutil.copy2(root/'packaging/appimage'/name,app/name)
icon=app/'.DirIcon'
icon.symlink_to('muxless-vr-bridge.png')
licenses=app/'usr/share/licenses';licenses.mkdir(parents=True,exist_ok=True)
shutil.copy2(root/"LICENSE",licenses/"Muxless-VR-Bridge.GPL-3.0-or-later")
shutil.copy2(root/'userspace/third_party/nlohmann/LICENSE.MIT',licenses/'nlohmann-json.MIT')
shutil.copy2(root/'userspace/third_party/picosha2/LICENSE',licenses/'PicoSHA2.MIT')
for p in (root/'build-portable/licenses').glob('COPYING*'):shutil.copy2(p,licenses/p.name)
# The patch list comes from the registry the manager was built with.
patches=sorted(json.loads(subprocess.run([str(root/'build-portable/muxless-vr-bridge-manager'),'--list-patches'],check=True,capture_output=True,text=True).stdout))
files=[p for p in sorted(app.rglob('*')) if p.is_file() and p.name!='payload.json']
payload={'version':version,'baseline':'glibc 2.28; x86-64; host Vulkan, Wayland and DRM libraries','patches':patches,'files':[{'path':str(p.relative_to(app)),'sha256':hashlib.sha256(p.read_bytes()).hexdigest()} for p in files]}
(app/'payload.json').write_text(json.dumps(payload,indent=2)+'\n')
# Reproducible image: modes independent of the builder's umask; timestamps,
# owners and xattrs fixed below.
for p in [app,*app.rglob('*')]:
 if not p.is_symlink():p.chmod(0o755 if p.is_dir() or p.stat().st_mode&0o100 else 0o644)
lock=json.loads((root/'packaging/appimage/toolchain-lock.json').read_text())
# Private per-user cache; the pinned hash is checked on every use.
cache=Path(os.environ.get('XDG_CACHE_HOME') or Path.home()/'.cache')/'muxless-vr-bridge';cache.mkdir(mode=0o700,parents=True,exist_ok=True)
tool=cache/f"appimagetool-{lock['tool_sha256'][:16]}.AppImage"
if not tool.exists() or hashlib.sha256(tool.read_bytes()).hexdigest()!=lock['tool_sha256']:
 data=urllib.request.urlopen(lock['tool_url'],timeout=60).read()
 if hashlib.sha256(data).hexdigest()!=lock['tool_sha256']:raise SystemExit('appimagetool integrity check failed')
 staged=tool.with_suffix('.part');staged.write_bytes(data);staged.chmod(0o755);staged.replace(tool)
output=dist/f'Muxless-VR-Bridge-{version}-x86_64.AppImage'
runtime=Path(staging.name)/'runtime-x86_64'
with urllib.request.urlopen(lock['appimage_runtime']['url'],timeout=30) as response:
    data=response.read()
if hashlib.sha256(data).hexdigest()!=lock['appimage_runtime']['sha256']:raise SystemExit('AppImage runtime integrity check failed')
runtime.write_bytes(data)
# mksquashfs stamps every inode and the image with SOURCE_DATE_EPOCH (default:
# the commit time) and sorts directory entries itself.
epoch=os.environ.get('SOURCE_DATE_EPOCH') or subprocess.run(['git','-C',str(root),'log','-1','--format=%ct'],capture_output=True,text=True,check=True).stdout.strip()
squashfs=[o for option in ['-processors','2','-all-root','-no-xattrs'] for o in ('--mksquashfs-opt',option)]
subprocess.run([str(tool),'-n','--runtime-file',str(runtime),*squashfs,str(app),str(output)],env={**os.environ,'APPIMAGE_EXTRACT_AND_RUN':'1','ARCH':'x86_64','SOURCE_DATE_EPOCH':epoch},check=True)
output.with_name(output.name+'.sha256').write_text(hashlib.sha256(output.read_bytes()).hexdigest()+'  '+output.name+'\n')
staging.cleanup()
print(output)
