"""Build the changed backend objects only, using the exact pinned compile flags."""
from pathlib import Path
import subprocess, shlex
root=Path(".cpu/out")
patch=Path("tests/spider_frame/jit.patch").resolve()
subprocess.run(["patch","-p1","--batch","-i",patch],cwd=".cpu/fex",check=True)
commands=subprocess.check_output(["ninja","-t","commands","FEXCore"],cwd=root,text=True)
files=[line[6:] for line in patch.read_text().splitlines() if line.startswith('+++ b/')]
for i,f in enumerate(files):
    assert 'ARM bitfield op' in (Path('.cpu/fex')/f).read_text() or 'SSA block' in (Path('.cpu/fex')/f).read_text()
    key=f.split('FEXCore/Source/')[-1]
    cmd,=[shlex.split(x) for x in commands.splitlines() if x.endswith('/'+key) and ' -c ' in x]
    cmd[cmd.index('-o')+1]=f'../override{i}.o'
    subprocess.run(cmd,cwd=root,check=True)
