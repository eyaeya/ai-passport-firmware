#!/usr/bin/env python3
"""Regenerate checked-in glyphs from a hash-verified local upstream font.

No network or package install here. Prepare lv_font_conv 1.5.3 with the adjacent
lockfile outside source (product/out), then pass its JS CLI and the source OTF.
"""
import argparse,hashlib,json,subprocess
from pathlib import Path
parser=argparse.ArgumentParser();parser.add_argument('--font',type=Path,required=True);parser.add_argument('--converter',type=Path,required=True)
a=parser.parse_args();here=Path(__file__).resolve().parent;meta=json.loads((here/'source.json').read_text())
if hashlib.sha256(a.font.read_bytes()).hexdigest()!=meta['font_sha256']:raise SystemExit('Source font hash mismatch')
version=subprocess.check_output(['node',str(a.converter),'--version'],text=True).strip()
if version!='1.5.3':raise SystemExit('Converter must be 1.5.3, got '+version)
for item in meta['generated']:
 size=item['size'];chars=(here/item['chars_file']).read_text().rstrip('\n');f=here/item['output']
 cmd=['node',str(a.converter),'--font',str(a.font),'--symbols',chars,'--size',str(size),'--bpp','2','--format','lvgl','--no-compress','--no-kerning','--lv-include','lvgl.h','--lv-font-name',f'ap_font_{size}','-o',str(f)]
 subprocess.run(cmd,check=True)
 text=f.read_text().replace(str(a.font),'NotoSansSC-Regular.otf (Sans2.004)').replace(str(f),item['output'])
 text=text.replace('    .user_data = NULL,', '#if LV_VERSION_CHECK(9, 5, 0)\n    .static_bitmap = 1, /* Uncompressed A2 in Flash; public raw glyph API. */\n#endif\n    .user_data = NULL,')
 f.write_text(text);item.update(glyphs=len(chars),bytes=f.stat().st_size,sha256=hashlib.sha256(f.read_bytes()).hexdigest())
(here/'source.json').write_text(json.dumps(meta,ensure_ascii=False,indent=2)+'\n')
