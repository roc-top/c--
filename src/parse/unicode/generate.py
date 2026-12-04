from pathlib import Path
from collections import defaultdict
import argparse
import hashlib
parser = argparse.ArgumentParser(description="Generate switch tables from Unicode 16.0.0 UCD files")
parser.add_argument("scripts", type=Path)
parser.add_argument("unicode_data", type=Path)
args = parser.parse_args()
assert hashlib.sha256(args.scripts.read_bytes()).hexdigest() == "9e88f0a677df47311106340be8ede2ecdacd9c1c931831218d2be6d5508e0039", "Expected Unicode 16.0.0 scripts data"
assert hashlib.sha256(args.unicode_data.read_bytes()).hexdigest() == "ff58e5823bd095166564a006e47d111130813dcf8bf234ef79fa51a870edb48f", "Expected Unicode 16.0.0 unicode_data data"
scripts=defaultdict(list)
for line in args.scripts.read_text().splitlines():
 line=line.split('#')[0].strip()
 if not line:continue
 r,n=map(str.strip,line.split(';'));r=r.split('..');scripts['Script.'+n].append((int(r[0],16),int(r[-1],16)))
cats=defaultdict(list);start=None
for line in args.unicode_data.read_text().splitlines():
 f=line.split(';');cp=int(f[0],16);n=f[1];cat=f[2]
 if n.endswith(', First>'):start=cp;continue
 lo=start if n.endswith(', Last>') else cp;start=None
 cats[cat].append((lo,cp))
for n,prefix in [('Letter','L'),('Punctuation','P')]:
 scripts['Category.'+n]=sorted(r for k,rs in cats.items() if k.startswith(prefix) for r in rs)
scripts['Category.DecimalNumber']=cats['Nd']
def merge(rs):
 out=[]
 for a,b in sorted(rs):
  if out and a<=out[-1][1]+1:out[-1]=(out[-1][0],max(b,out[-1][1]))
  else:out.append((a,b))
 return out
with Path(__file__).with_name('SwitchUnicode.h').open('w') as f:
 f.write('// Generated from Unicode 16.0.0 Scripts.txt and UnicodeData.txt.\n// Source: https://www.unicode.org/Public/16.0.0/ucd/\n// Unicode data license: https://www.unicode.org/license.txt\n#pragma once\n#include <map>\n#include <string>\n#include <vector>\n#include <utility>\n#include <cstdint>\ninline const std::map<std::string, std::vector<std::pair<uint64_t,uint64_t>>>& switchUnicodeSets() {\n static const std::map<std::string, std::vector<std::pair<uint64_t,uint64_t>>> data = {\n')
 for n,rs in sorted(scripts.items()):f.write('{"'+n+'",{'+','.join('{%d,%d}'%r for r in merge(rs))+'}},\n')
 f.write('}; return data;\n}\n')
