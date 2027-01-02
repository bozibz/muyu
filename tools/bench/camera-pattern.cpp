// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU test only. Generate a changing packed RAW10 pattern with no camera,
// filesystem or user image input. Compare every output sample against an
// independent box average and record the old top-left-only colour error.
#include "../../drivers/soc/camera/MuyuCameraIsp.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
using namespace muyu_cam_isp;
constexpr unsigned rawWidth = 4080, rawHeight = 3060;
constexpr unsigned outWidth = 1280, outHeight = 720;
constexpr unsigned stride = ((rawWidth*5/4)+63u)&~63u;
constexpr size_t pixels = size_t(outWidth)*outHeight;
using Clock = std::chrono::steady_clock;

void fill(uint8_t *raw, unsigned shift) {
    for (unsigned y = 0; y < rawHeight; ++y) {
        uint8_t *row = raw + size_t(y)*stride;
        for (unsigned x=0; x<rawWidth; x+=4) {
            uint16_t block[4];
            for (unsigned k=0;k<4;++k) {
                const unsigned col=(x+k+shift)%rawWidth;
                // Interleaved diagonal edges, smooth ramps and a neutral area.
                const bool edge=((col/2+y/2)%7)<3;
                const unsigned ramp=(col*511/rawWidth+y*239/rawHeight);
                const unsigned tint=col<rawWidth/3 ? 0u : (edge==bool(k&1)) ? 158u : 4u;
                block[k]=uint16_t(64u+ramp+tint);
            }
            raw10Pack4(row+size_t(x/4)*5,block[0],block[1],block[2],block[3]);
        }
    }
}

struct Check {
    uint64_t badLuma=0, oldError=0, newError=0, oldMismatch=0, changed=0;
    unsigned maxBefore=0, maxAfter=0;
};

Check check(const uint8_t *raw, BayerFmt fmt, const uint8_t *nv, const uint8_t *packed) {
    Check q{};
    const auto g=computeAeAwbGains(raw,rawWidth,rawHeight,stride,fmt,kDefaultBlk8);
    const uint64_t stepX=(uint64_t(rawWidth-2)<<16)/outWidth;
    const uint64_t stepY=(uint64_t(rawHeight-2)<<16)/outHeight;
    for (unsigned y=0;y<outHeight;y+=2) {
        for (unsigned x=0;x<outWidth;x+=2) {
            int u[4],v[4];
            for (unsigned i=0;i<4;++i) {
                const unsigned px=x+(i&1),py=y+(i>>1);
                const size_t index=size_t(py)*outWidth+px;
                const auto *a=raw + ((stepY*py>>16)&~1ULL)*stride;
                uint8_t red,green,blue;
                debayerPixelRgb(a,a+stride,unsigned(stepX*px>>16)&~1u,fmt,kDefaultBlk8,g,red,green,blue);
                u[i]=-38*red-74*green+112*blue+128*256;
                v[i]=112*red-94*green-18*blue+128*256;
                const auto gray=clampU8Range((66*red+129*green+25*blue+128)/256+16,16,235);
                if (gray!=nv[index] || gray!=packed[index*2]) ++q.badLuma;
            }
            for (unsigned j=0;j<2;++j) {
                const int *c=j ? v : u;
                const int before=clampU8Range((c[0]+128)/256,16,240);
                const int ref=clampU8Range((c[0]+c[1]+c[2]+c[3]+512)/1024,16,240);
                const int after=nv[pixels+size_t(y/2)*outWidth+x+j];
                const auto e0=unsigned(before>ref ? before-ref : ref-before);
                const auto e1=unsigned(after>ref ? after-ref : ref-after);
                q.changed += before!=after;
                q.oldMismatch += e0!=0;
                q.oldError += e0;
                q.newError += e1;
                q.maxBefore=std::max(q.maxBefore,e0);
                q.maxAfter=std::max(q.maxAfter,e1);
            }
        }
    }
    return q;
}
} // namespace

extern "C" int muyu_camera_pattern(int smoke) {
    std::vector<uint8_t> raw(size_t(stride)*rawHeight), nv(pixels*3/2), packed(pixels*2);
    const unsigned frames=smoke ? 1 : 12;
    printf("{\"source\":\"synthetic-raw10\",\"sensor_opened\":false,"
           "\"input\":[%u,%u],\"stride\":%u,\"output\":[%u,%u],\"smoke\":%s,\"cases\":[",
           rawWidth,rawHeight,stride,outWidth,outHeight,smoke?"true":"false");
    for (unsigned f=0;f<4;++f) {
        const auto fmt=static_cast<BayerFmt>(f);
        fill(raw.data(),f*97);
        if (debayerRaw10ToYuy2(raw.data(),rawWidth,rawHeight,stride,fmt,packed.data(),outWidth,outHeight) ||
            debayerRaw10ToNv12(raw.data(),rawWidth,rawHeight,stride,fmt,nv.data(),outWidth,outHeight)) return 4;
        const auto q=check(raw.data(),fmt,nv.data(),packed.data());
        if (q.badLuma || q.newError || !q.oldError || q.changed!=q.oldMismatch) return 5;
        printf("%s{\"bayer\":%u,\"luma_checked\":%zu,\"luma_mismatch\":%llu,"
               "\"chroma_checked\":%zu,\"old_mismatch\":%llu,\"old_abs_error\":%llu,"
               "\"max_old_error\":%u,\"new_abs_error\":%llu,\"max_new_error\":%u,\"nv12_us\":[",
               f?",":"",f,pixels,(unsigned long long)q.badLuma,pixels/2,(unsigned long long)q.oldMismatch,
               (unsigned long long)q.oldError,q.maxBefore,(unsigned long long)q.newError,q.maxAfter);
        // Exclude generation and comparison from the conversion timing.
        uint64_t sum=0;
        for (unsigned i=0;i<frames;++i) {
            fill(raw.data(),f*97+31*(i+1));
            auto t=Clock::now();
            if (debayerRaw10ToNv12(raw.data(),rawWidth,rawHeight,stride,fmt,nv.data(),outWidth,outHeight)) return 4;
            const auto us=std::chrono::duration<double,std::micro>(Clock::now()-t).count();
            for (size_t j=0;j<nv.size();j+=61) sum+=nv[j];
            printf("%s%.3f",i?",":"",us);
        }
        printf("],\"checksum\":%llu}",(unsigned long long)sum);
    }
    puts("]}");
    return 0;
}

#ifdef MUYU_PATTERN_STANDALONE
int main() { return muyu_camera_pattern(0); }
#endif
