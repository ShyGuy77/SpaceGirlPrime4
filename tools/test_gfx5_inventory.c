// Private, read-only A0 replay. Build with the two format functions extracted
// verbatim from exec.c by the host harness. Never print game IDs or shader data.
#define main gfx4_regression
#include "test_gfx4_shader_keys.c"
#undef main
#include "gfx5_keys.h"
#include "gfx5_formats.inc"
#include <pthread.h>
// Use the renderer's real mask and content-key routines with a test-local
// option, so the same record can be evaluated both ways within one process.
static bool g5_btex;
static pthread_once_t g5_once = PTHREAD_ONCE_INIT;
static void g5_init(void) {}
#include "gfx5_runtime.inc"

typedef struct { uint64_t vs, fs, content; ShaderKey v, f; } Variant;
static Variant variants[2][8192];
static int unique[2];
static void classify(int arm, const ShaderRec *r, ShaderKey v, ShaderKey f,
                     const ShaderInfo *vi, const ShaderInfo *fi) {
    g5_btex = arm != 0;
    uint32_t vm = sm_mask_of(vi), fm = sm_mask_of(fi);
    if (fi->nbtex) assert(fm == (arm ? gfx5_bound_mask(fi) : UINT32_MAX));
    v.stencil_slots &= vm; v.sint_slots &= vm;
    f.stencil_slots &= fm; f.sint_slots &= fm;
    Variant candidate = { r->vs, r->fs, prog_content_key(r->vs, r->fs, &v, &f), v, f };
    for (int i = 0; i < unique[arm]; ++i) {
        const Variant *old = &variants[arm][i];
        if (old->content != candidate.content) continue;
        // Check all reconstructed inputs, including VS-provided linkage.
        assert(old->vs == r->vs && old->fs == r->fs);
        assert(!memcmp(&old->v, &v, sizeof v) && !memcmp(&old->f, &f, sizeof f));
        return;
    }
    assert(unique[arm] < 8192);
    variants[arm][unique[arm]++] = candidate;
}

typedef struct { ShaderCodeHdr h; uint8_t *bytes; } Stage;
static Stage stages[8192];
static int count;
static Stage *stage(uint64_t h) {
    for (int i=0; i<count; i++) if (stages[i].h.hash==h) return &stages[i];
    return NULL;
}
static bool equal(const ShaderInfo *a, const ShaderInfo *b) {
    if (!a || !b || !a->msl || !b->msl || strcmp(a->msl,b->msl)) return false;
    ShaderInfo x,y;
    memcpy(&x,a,sizeof x); memcpy(&y,b,sizeof y);
    x.msl=y.msl=NULL;
    return !memcmp(&x,&y,sizeof x);
}
typedef struct { uint64_t vs,fs; uint32_t x,y; bool multi, btex, mixed, changed, seen; } Pair;
static Pair pairs[4096];
static ShaderRec records[8192];
static Pair *pair(const ShaderRec *r) {
    for (size_t i=0;i<sizeof pairs/sizeof *pairs;i++) {
        Pair *p=&pairs[i];
        if (!p->vs) *p=(Pair){.vs=r->vs,.fs=r->fs,.x=r->fstencil,.y=r->fsint};
        if (p->vs==r->vs && p->fs==r->fs) {
            p->multi |= p->x!=r->fstencil || p->y!=r->fsint;
            return p;
        }
    }
    abort();
}
static ShaderInfo *translate(Stage *s,int kind,ShaderKey *k) {
    return maxwell_translate(s->bytes,s->h.const_offset,kind,k);
}
int main(int argc,char **argv) {
    assert(argc==3);
    gfx4_regression();
    maxwell_disk_cache=false;
    FILE *file=fopen(argv[1],"rb");
    assert(file);
    ShaderCodeHdr h;
    while (fread(&h,sizeof h,1,file)==1) {
        assert(count<8192 && h.size && h.size<=16*1024*1024 && h.const_offset &&
               (uint64_t)h.const_offset+h.const_size==h.size);
        Stage *s=&stages[count++];
        s->h=h; s->bytes=calloc(1,h.size+128);
        assert(s->bytes && fread(s->bytes,1,h.size,file)==h.size && shader_code_hash(s->bytes,h.size)==h.hash);
    }
    fclose(file);
    file=fopen(argv[2],"rb");
    assert(file);
    char line[4096];
    int lines=0,n=0;
    while(fgets(line,sizeof line,file)) {
        if (line[0]!='G' || ++lines<=20000) continue;
        assert(n<8192 && shader_rec_parse(line,&records[n]));
        pair(&records[n++]);
    }
    fclose(file);
    int examined=0,missing=0,failed=0,changed=0,bad=0,positive=0,arrays=0,mixed=0,plain=0;
    for(int j=0;j<n;j++) {
        ShaderRec *r=&records[j];
        Pair *p=pair(r);
        Stage *vs=stage(r->vs),*fs=stage(r->fs);
        if(!vs || !fs) { missing++; continue; }
        ShaderKey v={0},f={0};
        v.glsl=f.glsl=1;
        v.flip_x=f.flip_x=(r->flags&SR_FLIP_X)!=0;
        v.flip_y=f.flip_y=(r->flags&SR_FLIP_Y)!=0;
        v.depth_minus_one=(r->flags&SR_DEPTH_MINUS_ONE)!=0;
        for(int i=0;i<r->nattrib;i++) v.attr_kind[i]=attr_kind(r->attrib[i]&255);
        for(int i=0;i<r->ncolor && i<8;i++) if(r->color[i]) f.rt_kind[i]=rt_kind(r->color[i]);
        ShaderInfo *vi=translate(vs,STAGE_VERTEX,&v);
        if(!vi || !vi->msl){failed++;continue;}
        f.vs_out_mask=vi->out_mask;
        f.stencil_slots=r->fstencil; f.sint_slots=r->fsint;
        ShaderInfo *a=translate(fs,STAGE_FRAGMENT,&f);
        if(!a || !a->msl){failed++;continue;}
        classify(0,r,v,f,vi,a);
        classify(1,r,v,f,vi,a);
        p->seen=true;
        uint32_t mask=gfx5_bound_mask(a);
        p->btex|=a->nbtex!=0;
        p->mixed|=a->nbtex && a->ntex;
        examined++;
        if(a->nbtex){arrays++; if(a->ntex) mixed++;}
        else plain++;
        ShaderKey k=f;
        k.stencil_slots&=mask; k.sint_slots&=mask;
        if(memcmp(&k,&f,sizeof k)){changed++;p->changed=true;}
        ShaderInfo *b=translate(fs,STAGE_FRAGMENT,&k);
        bad+=!equal(a,b); maxwell_free(b);
        // Vary BOTH integer classes only outside the observed dependency set.
        k.stencil_slots|=~mask; b=translate(fs,STAGE_FRAGMENT,&k);
        bad+=!equal(a,b); maxwell_free(b);
        k.stencil_slots&=mask; k.sint_slots|=~mask;
        b=translate(fs,STAGE_FRAGMENT,&k);
        bad+=!equal(a,b); maxwell_free(b);
        if(mask && mask!=UINT32_MAX) {
            uint32_t bit=mask&-mask;
            k.stencil_slots|=bit; k.sint_slots&=~bit;
            ShaderInfo *u=translate(fs,STAGE_FRAGMENT,&k);
            k.stencil_slots&=~bit; k.sint_slots|=bit;
            ShaderInfo *s=translate(fs,STAGE_FRAGMENT,&k);
            k.sint_slots&=~bit;
            ShaderInfo *z=translate(fs,STAGE_FRAGMENT,&k);
            if(u && s && z && u->msl && s->msl && z->msl && !equal(u,s) && !equal(s,z) && !equal(u,z)) positive++;
            else bad++;
            maxwell_free(u);maxwell_free(s);maxwell_free(z);
        }
        maxwell_free(a);maxwell_free(vi);
    }
    int multi=0,matched=0,bindless=0,both=0,diff=0;
    for(int i=0;i<4096;i++)if(pairs[i].multi){
        multi++;matched+=pairs[i].seen;bindless+=pairs[i].btex;both+=pairs[i].mixed;diff+=pairs[i].changed;
    }
    printf("A0 records=%d checked=%d missing=%d failed=%d arrays=%d mixed=%d ordinary=%d changed=%d typed=%d mismatches=%d\n",
           n,examined,missing,failed,arrays,mixed,plain,changed,positive,bad);
    printf("A0 multi=%d matched=%d btex=%d mixed=%d changed=%d\n",multi,matched,bindless,both,diff);
    printf("Reconstructed keys before=%d after=%d difference=%d\n",unique[0],unique[1],unique[0]-unique[1]);
    return bad || failed || !multi || matched!=multi || !positive || !diff || unique[1]>=unique[0];
}
