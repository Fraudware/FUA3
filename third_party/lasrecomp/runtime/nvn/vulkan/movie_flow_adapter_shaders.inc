/* SwitchRecomp movie-copy/caption-mask/dense-field adapter shaders. Apache-2.0. */
if(!strcmp(name,"movie_dense.frag")){
      *stage=STAGE_FRAGMENT;
      return "#version 450\nlayout(set=0,binding=0)uniform sampler2D f;\nlayout(push_constant)uniform P{vec4 a;vec4 b;}pc;\nlayout(location=0)out vec4 o;\nvoid main(){ivec2 p=ivec2(gl_FragCoord.xy),z=textureSize(f,0)-1;float x[9],y[9];int k=0;for(int j=-1;j<=1;j++)for(int i=-1;i<=1;i++){vec2 v=texelFetch(f,clamp(p+ivec2(i,j),ivec2(0),z),0).xy;x[k]=v.x;y[k]=v.y;k++;}for(int i=1;i<9;i++)for(int j=i;j>0;j--){if(x[j]<x[j-1]){float t=x[j];x[j]=x[j-1];x[j-1]=t;}if(y[j]<y[j-1]){float t=y[j];y[j]=y[j-1];y[j-1]=t;}}o=vec4(x[4],y[4],1,1); }\n";
    }

    /* Keep white movie captions out of the motion field. The union of current
       and previous caption pixels protects text appearing/disappearing at a cut.
       SwitchRecomp: the reach scales with the picture (pc.s.z = texels per step): at 4K the captions' dark outlines
       are twice as thick, and a 3-texel reach let the warp drag text from just outside it into a ghost line under
       each subtitle (it looked blurred). 9 x 5 samples over the band from 78% down; movie_mask_narrow.frag: the old one. */
    if (!strcmp(name,"movie_mask.frag")) {
        *stage=STAGE_FRAGMENT;
        return "#version 450\nlayout(set=0,binding=0) uniform sampler2D a;\nlayout(set=0,binding=1) uniform sampler2D b;\nlayout(push_constant) uniform P{vec4 s;vec4 z;}pc;\nlayout(location=0)out vec4 o;\nfloat textAt(sampler2D t,vec2 q){vec3 c=texture(t,q).rgb;return step(0.72,min(c.r,min(c.g,c.b)))*step(max(c.r,max(c.g,c.b))-min(c.r,min(c.g,c.b)),0.16); }\nvoid main(){vec2 q=gl_FragCoord.xy*pc.s.xy;float m=0; if(q.y>0.78)for(int y=-2;y<=2&&m<1.0;y++)for(int x=-4;x<=4;x++){vec2 p=q+vec2(x,y)*pc.s.xy*pc.s.z;m=max(m,max(textAt(a,p),textAt(b,p)));}o=vec4(m); }\n";
    }
    if (!strcmp(name,"movie_mask_narrow.frag")) {
        *stage=STAGE_FRAGMENT;
        return "#version 450\nlayout(set=0,binding=0) uniform sampler2D a;\nlayout(set=0,binding=1) uniform sampler2D b;\nlayout(push_constant) uniform P{vec4 s;vec4 z;}pc;\nlayout(location=0)out vec4 o;\nfloat textAt(sampler2D t,vec2 q){vec3 c=texture(t,q).rgb;return step(0.72,min(c.r,min(c.g,c.b)))*step(max(c.r,max(c.g,c.b))-min(c.r,min(c.g,c.b)),0.16); }\nvoid main(){vec2 q=gl_FragCoord.xy*pc.s.xy;float m=0; if(q.y>0.83)for(int y=-1;y<=1;y++)for(int x=-1;x<=1;x++){vec2 p=q+vec2(x,y)*pc.s.xy*3.0;m=max(m,max(textAt(a,p),textAt(b,p)));}o=vec4(m); }\n";
    }

    if (!strcmp(name, "movie_copy.frag")) {
        *stage=STAGE_FRAGMENT;
        return "#version 450\nlayout(set=0,binding=0) uniform sampler2D t;\nlayout(push_constant) uniform P {vec4 a;vec4 b;} pc;\nlayout(location=0) out vec4 o;\nvoid main(){o=vec4(texture(t,gl_FragCoord.xy*pc.a.xy).rgb,1); }\n";
    }
