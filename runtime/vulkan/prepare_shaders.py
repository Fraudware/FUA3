"""Prepare captured Maxwell translations for the native Vulkan backend.

Apache-2.0; see repository LICENSE.txt. Does not load or modify game assets.
Descriptor ABI: set0 VS, set1 FS, set2 compute. Bindings: CB0..17,
SSBO32..47, textures64..95, images96..103, parameters128, render scale129.
InstanceIndex requires firstInstance=0 until a base-instance correction is added.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess

STAGES={'0':('vert',0),'4':('frag',1),'cs':('comp',2)}

def adapt(source, stage, descriptor_set):
    source=re.sub(r'^#version[^\n]*', '#version 450', source, count=1)
    source=re.sub(r'^precision\s+[^;]+;\s*$', '', source, flags=re.M)
    source=source.replace('gl_VertexID','gl_VertexIndex').replace('gl_InstanceID','gl_InstanceIndex')
    descriptors=[]
    def resource(match):
        layout, qualifier, kind, name=match.groups()
        old=re.search(r'binding\s*=\s*(\d+)',layout)
        if not old:
            raise ValueError('resource without explicit binding: '+name)
        old=int(old.group(1))
        if name=='SWR_RS': binding=129; typ='uniform_buffer'
        elif re.fullmatch(r'S\d_CB\d+',name): binding=int(name.split('CB')[1]);typ='uniform_buffer'
        elif re.fullmatch(r'S\d_G\d+',name): binding=32+int(name.split('_G')[1]);typ='storage_buffer'
        elif re.fullmatch(r'S\d_tex\d+',name): binding=64+int(name.split('tex')[1]);typ='combined_image_sampler'
        elif re.fullmatch(r'img\d+',name): binding=96+int(name[3:]);typ='storage_image'
        else: raise ValueError('unrecognized descriptor: '+name)
        layout=re.sub(r'\bbinding\s*=\s*\d+',f'set={descriptor_set}, binding={binding}',layout)
        descriptors.append(dict(name=name,set=descriptor_set,binding=binding,type=typ))
        return f'layout({layout}) {qualifier}{kind} {name}'
    source=re.sub(r'layout\(([^)]*\bbinding\s*=\s*\d+[^)]*)\)\s*((?:(?:readonly|writeonly|coherent|restrict|highp|mediump)\s+)*)((?:uniform|buffer)\s+(?:(?:highp|mediump|lowp)\s+)?(?:[iu]?sampler\w+\s+|[iu]?image\w+\s+)?)' + r'(\w+)',resource,source)
    # Standalone GL uniforms are fields in one explicit Vulkan parameter block.
    fields=[]
    def parameter(m):
        fields.append(m.group(1));return ''
    source=re.sub(r'^uniform\s+((?:[iu]?vec[234]|float|int|uint)\s+\w+(?:\[\d+\])?);\s*$',parameter,source,flags=re.M)
    if fields:
        block='layout(std140, set=%d, binding=128) uniform SWR_Params {\n'%descriptor_set
        block+=''.join('  '+f+';\n' for f in fields)+'};\n'
        # Insert after directives, before global declarations/functions.
        at=source.index('\n')+1
        source=source[:at]+block+source[at:]
        descriptors.append(dict(name='SWR_Params',set=descriptor_set,binding=128,type='uniform_buffer',fields=fields))
    if stage=='frag' and 'out vec4 frag_color0;' in source:
        guard='{ '+''.join('if((floatBitsToUint(frag_color0.'+c+')&0x7fffffffu)>=0x7f800000u) frag_color0.'+c+'=0.0; ' for c in 'xyzw')+'return; }'
        source=source.replace('return;',guard)
    pairs=[(d['set'],d['binding']) for d in descriptors]
    if len(pairs)!=len(set(pairs)):raise ValueError('descriptor binding collision')
    return source,descriptors

def main():
    ap=argparse.ArgumentParser();ap.add_argument('captures',type=Path);ap.add_argument('output',type=Path);ap.add_argument('--compiler',required=True,type=Path);args=ap.parse_args()
    args.output.mkdir(parents=True,exist_ok=True);records=[];failures=[]
    for capture in sorted(args.captures.glob('shader_*.glsl')):
        suffix=capture.stem.rsplit('_',1)[-1]
        if suffix not in STAGES:continue
        stage,ds=STAGES[suffix]
        try:
            original=capture.read_text();source,bindings=adapt(original,stage,ds)
            shader=args.output/(capture.stem+'.'+stage);shader.write_text(source)
            output=shader.with_suffix('.spv')
            result=subprocess.run([str(args.compiler),'-V','--target-env','vulkan1.1','-S',stage,'-o',str(output),str(shader)],capture_output=True,text=True)
            if result.returncode:raise ValueError(result.stdout+result.stderr)
            records.append(dict(capture=capture.name,source_sha256=hashlib.sha256(original.encode()).hexdigest(),spirv=output.name,stage=stage,bindings=bindings))
        except Exception as exc:failures.append(dict(capture=capture.name,error=str(exc)))
    (args.output/'manifest.json').write_text(json.dumps(dict(shaders=records,failures=failures,first_instance_must_be_zero=True),indent=2))
    print(f'Vulkan shader preparation: {len(records)} compiled, {len(failures)} failed')
    for f in failures: print(f['capture'],f['error'][:500])
    return 1 if failures or not records else 0
if __name__=='__main__':raise SystemExit(main())
