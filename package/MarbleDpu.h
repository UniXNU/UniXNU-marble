// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-mixer SM7475 implementation of the fuxi DPU layer and QSEED contract.
// Register offsets here are relative to MDP (MDSS + 0x1000).
#pragma once
#include "MarbleDisplaySlots.h"
#include "MarbleUbwc.h"

extern "C" bool marble_hud_mix_layer(volatile uint32_t *mdp, uint32_t stage,
                                     uint32_t *stages, uint32_t *ext,
                                     uint32_t *fetch, uint32_t *flush) __attribute__((weak_import));
extern "C" bool marble_hud_detach_layer(volatile uint32_t *mdp) __attribute__((weak_import));

namespace MarbleDisplay {
struct Plane {
    int slot = -1;
    uint32_t stride = 0, format = 0;
    native_dpu::Geometry geom{};
};
struct Scene {
    Plane plane[layers]{};
    uint32_t background = 0xff000000;
    bool active = false;
    bool uses(int slot) const {
        for (const auto &p : plane) if (p.slot == slot) return true;
        return false;
    }
};

inline bool geometry(const uint32_t *src, const uint32_t *dst, uint32_t width, uint32_t height,
                     native_dpu::Geometry &out) {
    if (!width || !height || !native_legacy_rect_in_bounds(dst,width,height)) return false;
    auto edge = [](uint32_t p,uint32_t canvas,uint32_t panel) {
        return uint32_t((uint64_t(p)*panel+canvas/2)/canvas);
    };
    const auto x=edge(dst[0],width,1080), y=edge(dst[1],height,2400);
    const auto w=edge(dst[0]+dst[2],width,1080)-x, h=edge(dst[1]+dst[3],height,2400)-y;
    out={src[0],src[1],src[2],src[3],x,y,w,h};
    return w && h && src[2]<=5120 && src[2]<=4*w && w<=4*src[2] && src[3]<=4*h && h<=4*src[3];
}

// The scaler consumes Q21 pixel centers, including the signed half-pixel
// displacement for upscaling. See QcomDpu9FuxiScanout.h, qcom_dpu9_plan_qseed4_ex.
inline int32_t qseedLeftExt(int64_t init, int32_t tap) {
    const int64_t need = (init & ~0x7fffLL) - (int64_t(tap) << 21);
    return need < 0 ? int32_t((-need + 0x1fffffLL) >> 21) : -int32_t(need >> 21);
}
inline int32_t qseedRightExt(int64_t init, uint32_t outLen, uint32_t step, uint32_t srcLen, int32_t tap) {
    const int64_t endDiff = init + int64_t(outLen - 1u) * int64_t(step) - (int64_t(srcLen - 1u) << 21);
    const int64_t clean = (endDiff & ~0x7fffLL) + (int64_t(tap) << 21) +
                          ((endDiff & 0x1f8000LL) == 0 ? (1LL << 21) : 0LL);
    return clean > 0 ? int32_t((clean + 0x1fffffLL) >> 21) : -int32_t((-clean) >> 21);
}
struct Axis {
    uint32_t step, phase, preload;
    int32_t leftFtch, rightFtch;
    Axis(uint32_t src, uint32_t dst, unsigned taps) {
        step = uint32_t((uint64_t(src) << 21) / dst) & 0xffffffu;
        const int64_t init = ((int64_t(step) - (1LL << 21)) >> 1) + 0x4000LL;
        phase = uint32_t(init) & 0x1fffffu;
        const int32_t leftExt = qseedLeftExt(init, int32_t(taps));
        const int32_t rightExt = taps == 5u ? qseedRightExt(init, dst, step, src, 5) : 0;
        leftFtch = leftExt > 0 ? 0 : leftExt;
        rightFtch = rightExt > 0 ? 0 : rightExt;
        const int32_t minFtch = -int32_t(src > 0 ? src - 1u : 0u);
        if (leftFtch < minFtch) leftFtch = minFtch;
        if (rightFtch < minFtch) rightFtch = minFtch;
        if (int32_t(src) + leftFtch + rightFtch < 1) {
            leftFtch = 0;
            rightFtch = 0;
        }
        const int32_t n = (taps == 5u ? 12 : 4) + leftFtch - leftExt;
        preload = n < 1 ? 1u : (n > 127 ? 127u : uint32_t(n));
    }
};
inline void configureGeometry(volatile uint32_t *pipe,const native_dpu::Geometry &g,bool dx) {
    const uint32_t src=g.sw|(g.sh<<16), dst=g.dw|(g.dh<<16);
    pipe[0]=src;
    pipe[1]=(g.sx+g.sw)|((g.sy+g.sh)<<16);
    pipe[2]=g.sx|(g.sy<<16);
    pipe[3]=dst;
    pipe[4]=g.dx|(g.dy<<16);
    auto *q=pipe+0xa00/4;
    if (!g.scaled()) {
        for (unsigned off=0x100;off<=0x120;off+=0x10) {
            pipe[off/4]=0;
            pipe[off/4+1]=0;
            pipe[off/4+2]=src;
        }
        q[1]=0;
        return;
    }
    const Axis x(g.sw,g.dw,5),y(g.sh,g.dh,1);
    const uint32_t peLr=((uint32_t(x.rightFtch)&0xffu)<<24)|((uint32_t(x.leftFtch)&0xffu)<<8);
    const uint32_t reqW=uint32_t(int32_t(g.sw)+x.leftFtch+x.rightFtch);
    const uint32_t reqSrc=reqW|(g.sh<<16);
    for (unsigned off=0x100;off<=0x120;off+=0x10) {
        pipe[off/4]=peLr;
        pipe[off/4+1]=0;
        pipe[off/4+2]=reqSrc;
    }
    q[0x90/4]=x.phase; q[0x94/4]=y.phase;
    q[0x98/4]=x.phase; q[0x9c/4]=y.phase;
    q[0x10/4]=x.step; q[0x14/4]=y.step;
    q[0x18/4]=x.step; q[0x1c/4]=y.step;
    q[0x20/4]=(x.preload|(y.preload<<8))*0x10001u;
    q[0x40/4]=reqSrc; q[0x44/4]=reqSrc; q[0x48/4]=dst;
    q[1]=1u|(3u<<16)|(dx?0u:1u<<14)|(1u<<10)|(1u<<29);
}

struct Mixer {
    static constexpr unsigned ctl=0x15000/4, lm=0x44000/4;
    static constexpr uint32_t vig(unsigned n) { return (0x4000+n*0x2000)/4; }
    static constexpr unsigned bootRegs[] = {
        0,4,8,12,16,20,24,28,32,36,40,48,52,56,0x44,0x48,0x7c,0x170,0x200,
        0x100,0x104,0x108,0x110,0x114,0x118,0x120,0x124,0x128,
        0xa04,0xa10,0xa14,0xa18,0xa1c,0xa20,0xa40,0xa44,0xa48,0xa90,0xa94,0xa98,0xa9c
    };
    static constexpr unsigned routeRegs[] = {0,0x40,0x70,0xa0,0xfc};
    uint32_t boot[sizeof(bootRegs)/sizeof(unsigned)]{}, route[5]{}, border[2]{}, blend[8]{};
    uint32_t mask=0, lastBg=0;
    void detach(volatile uint32_t *m,unsigned i) const {
        auto *p=m+vig(i);
        p[0xa04/4]=0; p[0x200/4]=0; p[0x170/4]=0;
        p[0x38/4]=boot[13]&~1u;
        p[0x1c/4]=0; p[0x28/4]=0; p[0x44/4]=0; p[0x48/4]=boot[15];
        p[0x30/4]=boot[11]&0x3fffffffu;
        p[0x34/4]=boot[12];
    }
    bool saved=false, live=false;
    void capture(volatile uint32_t *m) {
        if (saved) return;
        unsigned n=0;
        for(auto off:bootRegs) boot[n++]=m[vig(0)+off/4];
        n=0;
        for(auto off:routeRegs) route[n++]=m[ctl+off/4];
        border[0]=m[lm+2]; border[1]=m[lm+4];
        for(unsigned i=0;i<8;i++) blend[i]=m[lm+(0x20+(3+i/2)*0x18)/4+i%2];
        saved=true;
    }
    uint32_t handoff(volatile uint32_t *m) {
        if (!live) return 0;
        for(unsigned i=1;i<layers;++i)if(mask&(1u<<(i==3?18:i)))detach(m,i);
        unsigned n=0;
        for(auto off:bootRegs) m[vig(0)+off/4]=boot[n++];
        n=0;
        for(auto off:routeRegs) m[ctl+off/4]=route[n++];
        m[lm+2]=border[0]; m[lm+4]=border[1];
        for(unsigned i=0;i<8;i++) m[lm+(0x20+(3+i/2)*0x18)/4+i%2]=blend[i];
        uint32_t flush=mask|(1u<<6)|(1u<<17)|1u;
        if (&marble_hud_detach_layer && marble_hud_detach_layer(m)) flush|=(1u<<11);
        mask=0; live=false;
        return flush;
    }
    uint32_t program(volatile uint32_t *m,const native_dpu::LayerDesc *planes,uint32_t bg,bool fast) {
        auto *c=m+ctl, *mix=m+lm;
        constexpr unsigned shifts[]={0,3,6,26};
        uint32_t next=0, fetch=0, stages=1u<<24, ext=0, stage=5;
        for(unsigned i=0;i<layers;++i) {
            const auto &l=planes[i];
            if(!l.active) {
                if(mask&(1u<<(i==3?18:i)))detach(m,i);
                continue;
            }
            auto *p=m+vig(i);
            const auto &u=l.ubwc;
            next|=1u<<(i==3?18:i);
            fetch|=1u<<(16+i);
            if(!fast) {
                if(i) {
                    constexpr unsigned qos[]={0x60,0x64,0x6c,0x74,0x78,0x134,0x330};
                    p[0x3c/4]=0; p[0x40/4]=0; p[0xb4/4]=0;
                    for(auto off:qos)if(const uint32_t v=m[vig(0)+off/4])p[off/4]=v;
                }
                const bool fp=l.format==native_dpu::kFmtRgba16f, ten=l.format==native_dpu::kFmtL10r;
                configureGeometry(p,l.geom,fp||ten);
                p[0x18/4]=0; p[0x20/4]=0;
                p[0x24/4]=l.stride; p[0x28/4]=u.active?u.flagPitch:0;
                const uint32_t bgra=boot[11]?((boot[11]&0x3fffffffu)|(1u<<8)):0x237ffu;
                const uint32_t fmt=fp?0x337ffu:ten?0x277ffu:bgra;
                p[0x30/4]=fmt|(u.active?2u<<30:0u);
                p[0x34/4]=fp||u.active?0x03010002u:ten||!boot[12]?0x03020001u:((boot[12]&0xffffffu)|0x03000000u);
                p[0x44/4]=u.active?(1u<<30)|(l.geom.scaled()?1u<<24:0u):boot[14];
                p[0x48/4]=u.active?MarbleUbwc::fetch:boot[15];
                if(u.active && l.geom.scaled())p[0x7c/4]=0;
                p[0x170/4]=0;
                p[0x200/4]=fp && l.transfer?1u<<4:0u;
                p[0x38/4]=(boot[13]&~1u)|(1u<<31)|uint32_t(u.active);
                const unsigned blendReg=(0x20+(stage-2)*0x18)/4;
                mix[blendReg+1]=0x00ff0000u;
                mix[blendReg]=0x600u;
                stages|=(stage&7u)<<shifts[i];
                ext|=(stage>>3)<<(2*i);
                ++stage;
            }
            p[0x14/4]=l.iova+(u.active?u.pixelOffset:0);
            p[0x18/4]=0;
            p[0x1c/4]=u.active?l.iova:0;
            p[0x20/4]=0;
        }
        uint32_t hudFlush=0;
        if(!fast) {
            auto expand=[](uint32_t x) {return ((x&255u)<<4)|((x&255u)>>4);};
            mix[2]=expand(bg>>8)|(expand(bg)<<16);
            mix[4]=(bg&0xffffffu)?expand(bg>>16)|(expand(bg>>24)<<16):0;
            if(&marble_hud_mix_layer)
                marble_hud_mix_layer(m,stage,&stages,&ext,&fetch,&hudFlush);
            c[0]=stages; c[0x40/4]=ext; c[0x70/4]=0; c[0xa0/4]=0; c[0xfc/4]=fetch;
        }
        const uint32_t flush=next|hudFlush|(fast && next?0u:mask|(1u<<6)|(1u<<17));
        lastBg=bg; mask=next; live=true;
        return flush;
    }
};
}
