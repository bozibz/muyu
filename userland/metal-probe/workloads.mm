// SPDX-License-Identifier: BSD-2-Clause-Patent
// Foreground-only, offscreen tests with input, backend and validation metadata.
// No persistent settings, file or network access.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include "workloads_cpu.h"
#include "varying_pixels.h"
#include "../cdsp-npu/include/muyu_dense3_fixture.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/sysctl.h>

namespace {
using namespace muyu::workloads;
[[noreturn]] void fail(NSString *what) {
    fprintf(stderr, "workloads: %s\n", what.UTF8String);
    exit(3);
}

NSString *machine() {
    char name[256] = {};
    size_t bytes = sizeof name;
    return sysctlbyname("hw.machine", name, &bytes, nullptr, 0) == 0 ? @(name) : @"unknown";
}
NSArray *times(const std::vector<double> &values) {
    NSMutableArray *arr = [NSMutableArray array];
    for (auto t : values) {
        if (!std::isfinite(t) || !(t > 0)) fail(@"invalid duration");
        [arr addObject:@(t)];
    }
    return arr;
}

NSArray *cpuTests(bool smoke) {
    const unsigned samples = smoke ? 2 : 15;
    NSMutableArray *rows = [NSMutableArray array];
    const auto search = astar(samples);
    if (!search.valid) fail(@"A* disagrees with BFS");
    [rows addObject:@{@"case":@"astar128", @"workers":@1, @"unit":@"expanded_nodes",
                      @"work":@(search.operations), @"wall_us":times(search.times), @"oracle":@"bfs"}];
    const size_t count = smoke ? 1048573 : 8u*1024u*1024u;
    for (unsigned w : {1u,2u,4u,8u}) {
        auto result = triad(w,samples,count);
        if (!result.valid) fail(@"triad output mismatch");
        [rows addObject:@{@"case":@"triad", @"workers":@(w), @"unit":@"bytes", @"work":@(result.operations),
                          @"wall_us":times(result.times), @"oracle":@"full_array"}];
    }
    return rows;
}


// Keep observations separate from the uninstrumented leaderboard-shaped
// cases. BusDdrMHz is the last accepted RPMh request, not a frequency meter.
int propertyInt(NSDictionary *d, NSString *key) {
    id value = [d objectForKey:key];
    return [value isKindOfClass:[NSNumber class]] ? [value intValue] : -1;
}

struct VoteRow {
    double wall, offset, cost;
    int valid, ddr, llcc, stage, failures, cpu[3], busy[3], soc, sample, mode;
};
static bool readTriple(const char *text, const char *key, int (&values)[3]) {
    const char *pos = std::strstr(text, key);
    int a, b, c;
    if (!pos || std::sscanf(pos + std::strlen(key), "%d/%d/%d", &a, &b, &c) != 3) return false;
    values[0]=a; values[1]=b; values[2]=c;
    return true;
}
static int readDecimal(const char *text,const char *key) {
    const char *pos = std::strstr(text, key);
    int value;
    return pos && std::sscanf(pos + std::strlen(key), "%d", &value)==1 ? value : -1;
}

static VoteRow readBus(io_service_t service, double wall, Clock::time_point origin) {
    const auto start = Clock::now();
    VoteRow r{wall, micros(origin), 0., 0, -1,-1,-1,-1, {-1,-1,-1}, {-1,-1,-1}, -1,-1,-1};
    @autoreleasepool {
        CFMutableDictionaryRef dict=nullptr;
        if (IORegistryEntryCreateCFProperties(service,&dict,kCFAllocatorDefault,0)==KERN_SUCCESS && dict) {
            NSDictionary *p = CFBridgingRelease(dict);
            r.ddr=propertyInt(p,@"BusDdrMHz");
            r.llcc=propertyInt(p,@"BusLlccMHzX10");
            r.stage=propertyInt(p,@"ThermalStage");
            r.failures=propertyInt(p,@"BusVoteFailures");
            r.valid=propertyInt(p,@"BusVoteConfirmed")==1 && propertyInt(p,@"BusVoteResult")==0 &&
                r.ddr>0 && r.llcc>0 && r.failures==0 && r.stage==0;
        }
        char text[2048]={};
        size_t n=sizeof(text)-1;
        if (!sysctlbyname("machdep.muyu_thermal",text,&n,nullptr,0)) {
            r.sample=readDecimal(text,"ms=");
            r.soc=readDecimal(text," soc=");
            r.mode=readDecimal(text," power_mode=");
            if (!readTriple(text," live_MHz=",r.cpu) || !readTriple(text," busy_pct=",r.busy) ||
                readDecimal(text," critical=")!=0 || readDecimal(text," stage=")!=0 ||
                readDecimal(text," shutdown=")!=1 || r.soc<0 || r.sample<0 || r.mode<0) r.valid=0;
        } else r.valid=0;
    }
    r.cost=micros(start);
    return r;
}

NSDictionary *busTests(bool smoke) {
    const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("MuyuThermal"));
    if (!service) fail(@"bus observer requires the MuyuThermal registry service");
    const unsigned samples=smoke ? 12 : 192;
    const size_t count=8u*1024u*1024u;
    const auto origin=Clock::now();
    NSMutableArray *rows=[NSMutableArray array];
    for (unsigned w : {1u,8u,2u,4u,4u,2u,8u,1u}) {
        std::vector<VoteRow> votes;
        votes.reserve(samples+4);
        auto m=triadObserved(w,samples,count,[&](unsigned, double wall) {
            votes.push_back(readBus(service,wall,origin));
        });
        if (!m.valid || votes.size()!=samples+4) fail(@"instrumented triad mismatch");
        NSMutableArray *series=[NSMutableArray array];
        for (const auto &v : votes)
            [series addObject:@[@(v.offset),@(v.wall),@(v.cost),@(v.valid),@(v.ddr),@(v.llcc),
                         @(v.stage),@(v.failures),@(v.sample),@(v.mode),@(v.soc),@(v.cpu[0]),
                         @(v.cpu[1]),@(v.cpu[2]),@(v.busy[0]),@(v.busy[1]),@(v.busy[2])]];
        [rows addObject:@{@"workers":@(w),@"bytes":@(m.operations),@"oracle":@"full_array",@"trace":series}];
        if (smoke && rows.count==2) break;
    }
    IOObjectRelease(service);
    return @{@"warmup":@3,@"samples":@(samples),@"vote":@"last_accepted_target",
             @"columns":@[@"at_us",@"wall_us",@"observer_us",@"valid",@"ddr_mhz",@"llcc_mhz_x10",
                       @"stage",@"failures",@"snapshot_ms",@"mode",@"soc_deci_c",@"e_mhz",@"p_mhz",@"x_mhz",
                       @"e_busy",@"p_busy",@"x_busy"],@"runs":rows};
}


constexpr char shaders[] = R"metal(
#include <metal_stdlib>
using namespace metal;
struct Params { uint steps; uint mode; float phase; float radius; };
struct Vertex { float4 pos [[position]]; float2 uv; };
vertex Vertex full(uint id [[vertex_id]]) {
    float2 st = float2((id<<1)&2, id&2);
    return {float4(st*2.f-1.f, 0.f, 1.f), st};
}
fragment float4 fp(Vertex v [[stage_in]], constant Params &p [[buffer(0)]]) {
    float4 x = float4(v.uv, v.uv.yx+0.05f) + p.phase;
    for (uint i=0; i<p.steps; ++i) {
        if (p.mode == 0) {
            x = fma(x, float4(1.001f,1.007f,0.999f,1.005f), x.yzwx * 0.007f);
            x = fract(fma(x, 1.012f, float4(0.071f,0.043f,0.003f,0.018f)));
        } else {
            float2 u = float2(sin(x.x+x.z),cos(x.y-x.w));
            float z = exp2(-fabs(x.y + 0.125f*x.w));
            x = mix(x, float4(u*0.5f+0.5f,z, u.x*u.y), 0.125f);
            x.z = fract(x.z + v.uv.x*0.01f + p.phase*0.03f);
            x.w = x.x>0.5f ? x.w+0.025f : x.w-0.025f;
        }
    }
    return float4(x.rgb,1.f);
}
fragment float4 march(Vertex v [[stage_in]], constant Params &p [[buffer(0)]]) {
    float3 dir = normalize(float3(2.f*v.uv-1.f,1.65f));
    float3 origin = float3(p.phase-0.1f,0.05f,-2.8f);
    float t=0.f, light=0.f, closest=4.f;
    for (uint i=0; i<p.steps; ++i) {
        float3 q=origin+dir*t;
        float a=length(float2(length(q.xy)-0.56f,q.z))-0.185f;
        float b=length(q-float3(0.1f,0.13f,0.06f))-0.22f;
        float d=min(a,b);
        closest=min(closest,abs(d));
        light+=0.016f/(1.f+28.f*abs(d));
        if (p.mode && (d<0.0004f || t>6.f)) break;
        t+=clamp(d,0.0002f,0.25f);
    }
    return float4(light,exp2(-8.f*closest),t*0.08f,1.f);
}
fragment float4 tex(Vertex v [[stage_in]], constant Params &p [[buffer(0)]], texture2d<float> img [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::repeat, filter::linear);
    const float2 xy=v.uv+float2(p.phase,0.f);
    return (img.sample(s,xy)+img.sample(s,xy.yx*1.375f)+img.sample(s,xy+0.0015f)+img.sample(s,xy.yx-0.002f))*0.25f;
}
struct Point { float4 pos [[position]]; float size [[point_size]]; float3 color; };
vertex Point particles(uint id [[vertex_id]], constant Params &p [[buffer(0)]]) {
    float2 v=(float2(id&255,id>>8)+0.5f)/256.f;
    float3 x=float3(v,p.phase);
    for (uint i=0;i<p.steps;++i) {
        x += float3(sin(x.y*7.f+x.z),cos(x.x*6.f-x.z),sin(x.x+x.y))*0.027f;
    }
    return {float4(x.xy*1.85f-0.925f+p.phase*0.05f,0.f,1.f),p.radius,float3(v,0.5f+x.z)};
}
fragment float4 pointColor(Point p [[stage_in]], float2 xy [[point_coord]]) {
    float2 d=xy-0.5f;
    return float4(p.color,0.6f*max(0.f,1.f-4.f*dot(d,d)));
}
)metal";
struct Params { uint32_t steps,mode; float phase,radius; };
struct Work {
    const char *name, *fragment;
    unsigned steps, mode;
    float radius;
    bool blend;
};
constexpr Work tasks[] = {
    {"alu96","fp",96,0,0,false}, {"sfu96","fp",96,1,0,false},
    {"march32","march",32,0,0,false}, {"march80","march",80,0,0,false},
    {"march80-early","march",80,1,0,false}, {"linear4","tex",4,0,0,false},
    {"points1","pointColor",0,0,1,false}, {"points4","pointColor",4,0,1,false},
    {"sprites","pointColor",4,0,4,false}, {"sprites-blend","pointColor",4,0,4,true}
};


void complete(id<MTLCommandBuffer> cb) {
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) fail(cb.error.localizedDescription ?: @"Metal command failed");
}
void collect(NSMutableArray *rows, id<MTLCommandBuffer> cb, Clock::time_point begin, Clock::time_point submitted) {
    const double wall = micros(begin);
    const double encode = std::chrono::duration<double,std::micro>(submitted-begin).count();
    double device = 0;
    if ([cb respondsToSelector:@selector(GPUStartTime)] && [cb respondsToSelector:@selector(GPUEndTime)] &&
        cb.GPUStartTime > 0 && cb.GPUEndTime > cb.GPUStartTime)
        device = 1e6 * (cb.GPUEndTime - cb.GPUStartTime);
    [rows addObject:@[@(encode),@(wall),device>0 && std::isfinite(device) ? @(device) : [NSNull null]]];
}

struct LoadSuite {
    id<MTLDevice> gpu;
    id<MTLCommandQueue> queue;
    id<MTLTexture> image, pattern;
    id<MTLBuffer> pixels;
    id<MTLLibrary> library;
    static constexpr unsigned side=1024, row=side*4, bytes=side*row;
    explicit LoadSuite(id<MTLDevice> device) : gpu(device) {
        queue = [device newCommandQueue];
        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                    width:side height:side mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageRenderTarget;
        image = [device newTextureWithDescriptor:d];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead;
        pattern = [device newTextureWithDescriptor:d];
        pixels = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        if (!queue || !image || !pattern || !pixels) fail(@"allocation");
        std::vector<uint32_t> data(side*side);
        for (unsigned i=0;i<data.size();++i) {
            uint32_t x=i%side, y=i/side;
            data[i]=0xff000000u|((x^y)&255u)<<16|(y&255u)<<8|(x&255u);
        }
        [pattern replaceRegion:MTLRegionMake2D(0,0,side,side) mipmapLevel:0 withBytes:data.data() bytesPerRow:row];
        NSError *error=nil;
        library=[device newLibraryWithSource:[NSString stringWithUTF8String:shaders] options:nil error:&error];
        if (!library) fail(error.localizedDescription ?: @"library");
    }
    id<MTLRenderPipelineState> make(const Work &w) {
        auto desc=[MTLRenderPipelineDescriptor new];
        desc.vertexFunction=[library newFunctionWithName:w.radius ? @"particles" : @"full"];
        desc.fragmentFunction=[library newFunctionWithName:@(w.fragment)];
        auto color=desc.colorAttachments[0];
        color.pixelFormat=image.pixelFormat;
        if (w.blend) {
            color.blendingEnabled=YES;
            color.sourceRGBBlendFactor=MTLBlendFactorSourceAlpha;
            color.destinationRGBBlendFactor=MTLBlendFactorOneMinusSourceAlpha;
            color.sourceAlphaBlendFactor=MTLBlendFactorOne;
            color.destinationAlphaBlendFactor=MTLBlendFactorZero;
        }
        NSError *error=nil;
        id<MTLRenderPipelineState> state=[gpu newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!state) fail(error.localizedDescription ?: @"pipeline");
        return state;
    }
    id<MTLCommandBuffer> draw(id<MTLRenderPipelineState> pipeline, const Work &w, unsigned frame) {
        auto cb=[queue commandBuffer];
        auto rp=[MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture=image;
        rp.colorAttachments[0].loadAction=MTLLoadActionClear;
        rp.colorAttachments[0].clearColor=MTLClearColorMake(0,0,0,1);
        rp.colorAttachments[0].storeAction=MTLStoreActionStore;
        auto enc=[cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) fail(@"encoder");
        [enc setRenderPipelineState:pipeline];
        Params p{w.steps,w.mode,float(frame%64)/256.0f,w.radius};
        if (w.radius) {
            [enc setVertexBytes:&p length:sizeof(p) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:65536];
        } else {
            [enc setFragmentBytes:&p length:sizeof(p) atIndex:0];
            if (!strcmp(w.fragment,"tex")) [enc setFragmentTexture:pattern atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
        return cb;
    }
    NSDictionary *verify(id<MTLRenderPipelineState> pipeline,const Work &w,unsigned frame) {
        auto cb=draw(pipeline,w,frame);
        auto copy=[cb blitCommandEncoder];
        if (!copy) fail(@"readback");
        [copy copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(side,side,1) toBuffer:pixels destinationOffset:0
        destinationBytesPerRow:row destinationBytesPerImage:bytes];
        [copy endEncoding];
        [cb commit];
        complete(cb);
        auto ptr=static_cast<const uint8_t *>(pixels.contents);
        uint64_t checksum=14695981039346656037ULL, sums[3]={};
        unsigned lit=0, different=0;
        for (unsigned i=0;i<bytes;i+=4) {
            lit+=bool(ptr[i]|ptr[i+1]|ptr[i+2]);
            different+=bool(ptr[i]!=ptr[0] || ptr[i+1]!=ptr[1] || ptr[i+2]!=ptr[2]);
            for (unsigned c=0;c<3;++c) {
                sums[c]+=ptr[i+c];
                checksum=(checksum^ptr[i+c])*1099511628211ULL;
            }
        }
        if (lit<1000 || different<1000) fail(@"flat or missing render");
        return @{@"hash":[NSString stringWithFormat:@"%016llx",(unsigned long long)checksum],
                 @"rgb_sum":@[@(sums[0]),@(sums[1]),@(sums[2])],@"active_pixels":@(lit)};
    }
    NSDictionary *measure(const Work &w, bool smoke) {
        auto init=Clock::now();
        auto pipeline=make(w);
        double setup=micros(init);
        auto first=verify(pipeline,w,7);
        NSMutableArray *rows=[NSMutableArray array];
        unsigned warm=smoke?1:8, samples=smoke?2:32;
        for (unsigned i=0;i<warm+samples;++i) @autoreleasepool {
            auto start=Clock::now();
            auto cb=draw(pipeline,w,i);
            [cb commit];
            auto submitted=Clock::now();
            complete(cb);
            if (i>=warm) collect(rows,cb,start,submitted);
        }
        auto second=verify(pipeline,w,7), other=verify(pipeline,w,39);
        if (![second isEqual:first] || [first isEqual:other]) fail([NSString stringWithFormat:@"invalid replay %@",@(w.name)]);
        return @{@"case":@(w.name),@"steps":@(w.steps),@"blend":@(w.blend),@"radius":@(w.radius),
                 @"setup_us":@(setup),@"samples_us":rows,@"warmup":@(warm),@"images":@[first,other],
                 @"unit":w.radius?@"points":@"pixels",@"work":@(w.radius?65536u:side*side)};
    }
};

NSArray *graphicsTests(id<MTLDevice> device,bool smoke) {
    LoadSuite suite(device);
    NSMutableArray *r=[NSMutableArray array];
    for (auto &w:tasks) @autoreleasepool { [r addObject:suite.measure(w,smoke)]; }
    return r;
}


constexpr char denseCode[]=R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void dense(device const half *input [[buffer(0)]], device const half *matrix [[buffer(1)]],
                  device half *output [[buffer(2)]], constant uint &columns [[buffer(3)]],
                  uint2 index [[thread_position_in_grid]]) {
    float sum=0;
    for (uint j=0;j<256;++j) sum=fma(float(input[index.y*256+j]),float(matrix[index.x*256+j]),sum);
    output[index.y*columns+index.x]=half(columns==256?max(0.f,sum):sum);
}
)metal";

using Half= _Float16;
constexpr unsigned hidden=MuyuDense3Width;
constexpr unsigned rows=MuyuDense3Rows;
constexpr unsigned last=MuyuDense3Last;

void denseCPU(const Half *input,const Half *matrix,Half *a,Half *b,Half *out) {
    for (unsigned l=0;l<3;++l) {
        auto dst=l==0?a:l==1?b:out;
        const unsigned cols=l==2?last:hidden;
        for (unsigned row=0;row<rows;++row)
            for (unsigned j=0;j<cols;++j) {
                double sum=0;
                for (unsigned k=0;k<hidden;++k)
                    sum+=double(input[row*hidden+k])*double(matrix[j*hidden+k]);
                dst[row*cols+j]=Half(l==2?sum:std::max(0.,sum));
            }
        input=dst;
        matrix+=cols*hidden;
    }
}

NSDictionary *checkLayer(const Half *actual, const Half *expect, size_t count) {
    uint64_t hash=14695981039346656037ULL,ref=hash;
    unsigned invalid=0,changed=0,zeros=0,untouched=0,expectedBits=0,actualBits=0;
    double maximum=0,sum=0;
    size_t first=count;
    for (size_t j=0;j<count;++j) {
        uint16_t got=0,want=0;
        memcpy(&got,&actual[j],2);
        memcpy(&want,&expect[j],2);
        hash=(hash^got)*1099511628211ULL;
        ref=(ref^want)*1099511628211ULL;
        if ((got&0x7fffu)==0) ++zeros;
        if (got==0xffffu) ++untouched;
        if (actual[j]==expect[j]) continue;
        if (first==count) {first=j;expectedBits=want;actualBits=got;}
        ++changed;
        if (!std::isfinite(float(actual[j]))) {++invalid;continue;}
        const auto error=std::fabs(double(actual[j])-double(expect[j]));
        maximum=std::max(maximum,error);
        sum+=error;
    }
    return @{@"elements":@(count),@"mismatch":@(changed),@"nonfinite":@(invalid),@"untouched":@(untouched),@"zero":@(zeros),
             @"first":first==count?[NSNull null]:@(first),@"first_ref_bits":@(expectedBits),@"first_actual_bits":@(actualBits),
             @"max_finite_error":@(maximum),@"sum_finite_error":@(sum),
             @"actual_hash":[NSString stringWithFormat:@"%016llx",(unsigned long long)hash],
             @"reference_hash":[NSString stringWithFormat:@"%016llx",(unsigned long long)ref]};
}

// No timings: compare intermediate results before making any speed claim.
// Change one pipeline condition at a time. The same two CPU fixtures are
// shared with the normal benchmark and the CDSP test.
NSArray *denseDiagnostic(id<MTLDevice> device) {
    auto q=[device newCommandQueue];
    if (!q) fail(@"no queue for validation");
    NSMutableArray *list=[NSMutableArray array];
    for (unsigned variant=0;variant<7;++variant) @autoreleasepool {
        const bool split=variant==1 || variant==4;
        const bool separate=variant==2 || variant==4;
        const bool noFast=variant==3 || variant==4;
        const unsigned bw=variant==5?64:8;
        auto options=[MTLCompileOptions new];
        if (noFast) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            options.fastMathEnabled=NO;
#pragma clang diagnostic pop
        }
        NSError *problem=nil;
        NSString *code=[NSString stringWithUTF8String:denseCode];
        if (variant==6) {
            // Accumulate four independent partial sums. These particular
            // dyadic inputs have no order dependence in 32-bit arithmetic.
            code=[code stringByReplacingOccurrencesOfString:
                @"float sum=0;\n    for (uint j=0;j<256;++j) sum=fma(float(input[index.y*256+j]),float(matrix[index.x*256+j]),sum);"
                withString:@"float4 s=float4(0.f);\n"
                "    for (uint j=0;j<256;j+=4) { uint a=index.y*256+j,b=index.x*256+j;\n"
                "        s=fma(float4(input[a],input[a+1],input[a+2],input[a+3]),"
                "float4(matrix[b],matrix[b+1],matrix[b+2],matrix[b+3]),s); }\n"
                "    float sum=(s.x+s.y)+(s.z+s.w);"];
            if ([code isEqualToString:[NSString stringWithUTF8String:denseCode]]) fail(@"vector kernel not defined");
        }
        auto lib=[device newLibraryWithSource:code options:noFast?options:nil error:&problem];
        if (!lib) fail(problem.localizedDescription ?: @"diagnostic library");
        auto state=[device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"dense"] error:&problem];
        if (!state || state.maxTotalThreadsPerThreadgroup<64) fail(problem.localizedDescription ?: @"diagnostic pipeline");
        for (unsigned seed:{735u,8635u}) @autoreleasepool {
            std::vector<Half> a(rows*hidden),b(rows*hidden),expected(rows*last);
            id<MTLBuffer> data[4],weights[3];
            for (unsigned i=0;i<4;++i) {
                data[i]=[device newBufferWithLength:rows*hidden*2 options:MTLResourceStorageModeShared];
                if (!data[i]) fail(@"diagnostic data");
                memset(data[i].contents,0xff,rows*hidden*2);
            }
            auto all=[device newBufferWithLength:2*MuyuDense3Coefficients options:MTLResourceStorageModeShared];
            if (!all) fail(@"diagnostic weight allocation");
            muyu_dense3_fixture(seed,(uint16_t *)data[0].contents,(uint16_t *)all.contents);
            denseCPU((const Half *)data[0].contents,(const Half *)all.contents,a.data(),b.data(),expected.data());
            for (unsigned layer=0;layer<3;++layer) {
                const auto m=(const Half *)all.contents+layer*hidden*hidden;
                const auto bytes=hidden*(layer==2?last:hidden)*2;
                weights[layer]=separate?[device newBufferWithBytes:m length:bytes options:MTLResourceStorageModeShared]:all;
                if (!weights[layer]) fail(@"diagnostic weights");
            }
            auto cb=[q commandBuffer];
            for (unsigned layer=0;layer<3;++layer) {
                const unsigned columns=layer==2?last:hidden;
                auto enc=[cb computeCommandEncoder];
                if (!enc) fail(@"diagnostic encoder");
                [enc setComputePipelineState:state];
                [enc setBuffer:data[layer] offset:0 atIndex:0];
                [enc setBuffer:weights[layer] offset:separate?0:layer*hidden*hidden*2 atIndex:1];
                [enc setBuffer:data[layer+1] offset:0 atIndex:2];
                [enc setBytes:&columns length:4 atIndex:3];
                [enc dispatchThreadgroups:MTLSizeMake(columns/bw,rows/(64/bw),1)
                    threadsPerThreadgroup:MTLSizeMake(bw,64/bw,1)];
                [enc endEncoding];
                if (split || layer==2) {
                    [cb commit];
                    complete(cb);
                    if (layer!=2) cb=[q commandBuffer];
                }
            }
            NSArray *layers=@[checkLayer((const Half *)data[1].contents,a.data(),a.size()),
                              checkLayer((const Half *)data[2].contents,b.data(),b.size()),
                              checkLayer((const Half *)data[3].contents,expected.data(),expected.size())];
            [list addObject:@{@"variant":@(variant),@"seed":@(seed),@"split":@(split),@"individual_buffers":@(separate),
                              @"fast_math_off":@(noFast),@"group_width":@(bw),@"unroll":@(variant==6?4:1),@"layers":layers}];
        }
    }
    return list;
}


// Validate the representable range, boundary rounding and ties without
// relying on the device's own widening operation to generate inputs.
NSDictionary *halfRange(id<MTLDevice> device) {
    constexpr unsigned count=65536;
    auto q=[device newCommandQueue];
    NSError *error=nil;
    auto options=[MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    options.fastMathEnabled=NO;
#pragma clang diagnostic pop
    auto lib=[device newLibraryWithSource:@R"half(
#include <metal_stdlib>
using namespace metal;
kernel void convertRange(device const ushort *h [[buffer(0)]], device const uint *f [[buffer(1)]],
                         device uint *wide [[buffer(2)]], device ushort *narrow [[buffer(3)]],
                         uint i [[thread_position_in_grid]]) {
    wide[i] = as_type<uint>(float(as_type<half>(h[i])));
    narrow[i] = as_type<ushort>(half(as_type<float>(f[i])));
}
)half" options:options error:&error];
    if (!q || !lib) fail(error.localizedDescription ?: @"range test library");
    auto pipeline=[device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"convertRange"] error:&error];
    if (!pipeline) fail(error.localizedDescription ?: @"range test pipeline");
    id<MTLBuffer> b[4];
    for (unsigned i=0;i<4;++i) {
        b[i]=[device newBufferWithLength:count*(i==0 || i==3?2:4) options:MTLResourceStorageModeShared];
        if (!b[i]) fail(@"range buffer");
    }
    auto h=static_cast<uint16_t *>(b[0].contents);
    auto f=static_cast<uint32_t *>(b[1].contents);
    auto wide=static_cast<uint32_t *>(b[2].contents);
    auto narrow=static_cast<uint16_t *>(b[3].contents);
    unsigned widening=0,narrowing=0,smallIn=0,smallOut=0,ties=0,other=0;
    for (unsigned pass=0;pass<2;++pass) {
        for (unsigned i=0;i<count;++i) {
            h[i]=uint16_t(i);
            Half value;
            memcpy(&value,&h[i],2);
            float v=pass?std::ldexp(float(int(i)-32768),-25):float(value);
            memcpy(&f[i],&v,4);
        }
        memset(wide,0xa5,count*4);
        memset(narrow,0xa5,count*2);
        auto cb=[q commandBuffer];
        auto enc=[cb computeCommandEncoder];
        if (!cb || !enc) fail(@"range encoder");
        [enc setComputePipelineState:pipeline];
        for (unsigned i=0;i<4;++i) [enc setBuffer:b[i] offset:0 atIndex:i];
        [enc dispatchThreadgroups:MTLSizeMake(count/64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [enc endEncoding];
        [cb commit];
        complete(cb);
        for (unsigned i=0;i<count;++i) {
            Half input;
            memcpy(&input,&h[i],2);
            float v=float(input),src,got;
            memcpy(&src,&f[i],4);
            memcpy(&got,&wide[i],4);
            if (!pass && !(std::isnan(v)&&std::isnan(got)) && memcmp(&v,&got,4)) {
                widening++;
                if ((h[i]&0x7fff)<0x400 && (h[i]&0x3ff)) smallIn++;
            }
            Half target=Half(src),out;
            memcpy(&out,&narrow[i],2);
            if (!(std::isnan(float(target)) && std::isnan(float(out))) && memcmp(&target,&out,2)) {
                if (!pass) {
                    narrowing++;
                    if ((h[i]&0x7fff)<0x400 && (h[i]&0x3ff)) smallOut++;
                } else {
                    if (i&1u) ++ties;
                    else ++other;
                }
            }
        }
    }
    return @{@"patterns":@(count),@"widen_errors":@(widening),@"widen_subnormal_errors":@(smallIn),
             @"narrow_errors":@(narrowing),@"narrow_subnormal_errors":@(smallOut),
             @"grid_errors":@(ties+other),@"odd_grid_errors":@(ties),@"exact":@(!(widening||narrowing||ties||other))};
}

// Explicit smoke only. One command buffer, three tiny offscreen draws.
NSDictionary *varyingSmoke(id<MTLDevice> device) {
    using namespace muyu::varying;
    const auto start = Clock::now();
    auto options = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    options.fastMathEnabled = NO;
#pragma clang diagnostic pop
    NSError *error = nil;
    auto lib = [device newLibraryWithSource:@R"varying(
#include <metal_stdlib>
using namespace metal;
struct Color { float4 p [[position]]; half4 value; };
struct Mixed { float4 p [[position]]; half value; float guard; };
static float4 corner(uint i) {
    return float4(i == 1 ? 3.f : -1.f, i == 2 ? 3.f : -1.f, 0.f, 1.f);
}
vertex Color colorVertex(uint i [[vertex_id]]) {
    return {corner(i), as_type<half4>(ushort4(0x7c00, 0x7bff, 0xfc00, 0x3800))};
}
fragment float4 colorDirect(Color v [[stage_in]]) { return float4(v.value); }
fragment float4 colorSwizzle(Color v [[stage_in]]) { return float4(v.value).xzyw; }
vertex Mixed mixedVertex(uint i [[vertex_id]]) {
    return {corner(i), as_type<half>(ushort(i == 1 ? 0x3c03 : 0x3c00)), as_type<float>(0x3f800800u)};
}
fragment float4 mixedColor(Mixed v [[stage_in]]) {
    return float4(float(v.value), v.guard, 0.25f, 1.f);
}
)varying" options:options error:&error];
    if (!lib) fail(error.localizedDescription ?: @"varying library");
    struct Draw { Pattern pattern; const char *name, *vertex, *fragment; };
    constexpr Draw draws[] = {
        {Pattern::Direct, "direct", "colorVertex", "colorDirect"},
        {Pattern::Swizzle, "swizzle", "colorVertex", "colorSwizzle"},
        {Pattern::Gradient, "gradient", "mixedVertex", "mixedColor"}
    };
    constexpr unsigned cases = sizeof(draws) / sizeof(draws[0]);
    auto queue = [device newCommandQueue];
    auto cb = [queue commandBuffer];
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                width:side height:side mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    auto image = [device newTextureWithDescriptor:desc];
    auto results = [device newBufferWithLength:cases * imageBytes options:MTLResourceStorageModeShared];
    if (!cb || !image || !results.contents) fail(@"varying allocation");
    memset(results.contents, 0xa5, cases * imageBytes);
    for (unsigned i = 0; i < cases; ++i) {
        auto pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = [lib newFunctionWithName:@(draws[i].vertex)];
        pipeline.fragmentFunction = [lib newFunctionWithName:@(draws[i].fragment)];
        if (!pipeline.vertexFunction || !pipeline.fragmentFunction) fail(@"varying shader entry");
        pipeline.colorAttachments[0].pixelFormat = image.pixelFormat;
        auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
        if (!state) fail(error.localizedDescription ?: @"varying pipeline");
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = image;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (!enc) fail(@"varying render encoder");
        [enc setRenderPipelineState:state];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        auto blit = [cb blitCommandEncoder];
        if (!blit) fail(@"varying blit encoder");
        [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                  sourceSize:MTLSizeMake(side,side,1) toBuffer:results destinationOffset:i * imageBytes
         destinationBytesPerRow:rowBytes destinationBytesPerImage:imageBytes];
        [blit endEncoding];
    }
    const auto submitted = Clock::now();
    [cb commit];
    complete(cb);
    auto rows = [NSMutableArray array];
    unsigned bad = 0;
    for (unsigned i = 0; i < cases; ++i) {
        auto r = check(draws[i].pattern, static_cast<const uint8_t *>(results.contents) + i * imageBytes);
        bad += r.mismatches;
        NSMutableDictionary *row = [@{@"case":@(draws[i].name), @"pixels":@(count), @"mismatches":@(r.mismatches),
                                       @"finite_controls":@(r.controls), @"control_errors":@(r.controlErrors),
                                       @"channel_errors":@[@(r.errors[0]), @(r.errors[1]), @(r.errors[2]), @(r.errors[3])]} mutableCopy];
        if (draws[i].pattern == Pattern::Gradient) {
            auto first = [NSMutableArray arrayWithCapacity:side];
            for (auto word : r.firstRow) [first addObject:@(word)];
            row[@"gradient"] = @{@"linear_mismatches":@(r.floatErrors), @"half_even_mismatches":@(r.errors[0]),
                                 @"half_zero_mismatches":@(r.truncErrors), @"nonfinite":@(r.nonfinite),
                                 @"first_row_bits":first, @"row_differences":@(r.differsFromFirstRow)};
            if (!r.nonfinite)
                row[@"linear_error"] = @{@"mae":@(r.absoluteSum / count), @"max":@(r.maximum),
                                         @"bias":@(r.errorSum / count), @"rmse":@(std::sqrt(r.squareSum / count))};
        } else {
            row[@"infinite_inputs"] = @{@"infinity":@(r.infinity), @"half_max":@(r.halfMax),
                                        @"float_max":@(r.floatMax), @"other":@(r.other)};
        }
        if (r.mismatches) {
            auto bits = [](const Pixel &p) { return @[@(p[0]), @(p[1]), @(p[2]), @(p[3])]; };
            row[@"first_xy"] = @[@(r.first % side), @(r.first / side)];
            row[@"expected_bits"] = bits(r.wanted);
            row[@"actual_bits"] = bits(r.actual);
        }
        [rows addObject:row];
    }
    return @{@"format":@"rgba32float", @"pixels":@(cases * count), @"mismatches":@(bad),
             @"exact_reference":@"signed_infinity_and_half_nearest_even",
             @"exact":@(bad == 0), @"cases":rows, @"submit_to_check_us":@(micros(submitted)), @"wall_us":@(micros(start))};
}

NSDictionary *denseTest(id<MTLDevice> device,bool smoke) {
    const auto start=Clock::now();
    auto q=[device newCommandQueue];
    NSError *error=nil;
    auto lib=[device newLibraryWithSource:[NSString stringWithUTF8String:denseCode] options:nil error:&error];
    if (!lib || !q) fail(error.localizedDescription ?: @"dense kernel");
    auto state=[device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"dense"] error:&error];
    if (!state || state.maxTotalThreadsPerThreadgroup<64) fail(error.localizedDescription ?: @"dense pipeline");
    id<MTLBuffer> data[4];
    for (unsigned i=0;i<4;++i) {
        data[i]=[device newBufferWithLength:rows*hidden*sizeof(Half) options:MTLResourceStorageModeShared];
        if (!data[i]) fail(@"dense storage");
    }
    auto weights=[device newBufferWithLength:MuyuDense3Coefficients*sizeof(Half) options:MTLResourceStorageModeShared];
    if (!weights) fail(@"dense weights");
    double setup=micros(start);
    const unsigned warm=smoke?1:4,count=smoke?2:16;
    std::vector<Half> a(rows*hidden),b(rows*hidden),oracle(rows*last);
    NSMutableArray *results=[NSMutableArray array];
    for (unsigned seed : {735u,8635u}) {
        muyu_dense3_fixture(seed,(uint16_t *)data[0].contents,(uint16_t *)weights.contents);
        auto beginCPU=Clock::now();
        denseCPU((const Half *)data[0].contents,(const Half *)weights.contents,a.data(),b.data(),oracle.data());
        double refUs=micros(beginCPU);
        NSMutableArray *samples=[NSMutableArray array];
        for (unsigned r=0;r<warm+count;++r) @autoreleasepool {
            memset(data[3].contents,0xff,rows*last*sizeof(Half));
            auto begin=Clock::now();
            auto cb=[q commandBuffer];
            for (unsigned layer=0;layer<3;++layer) {
                const unsigned columns=layer==2?last:hidden;
                auto enc=[cb computeCommandEncoder];
                if (!enc) fail(@"dense dispatch");
                [enc setComputePipelineState:state];
                [enc setBuffer:data[layer] offset:0 atIndex:0];
                [enc setBuffer:weights offset:layer*hidden*hidden*sizeof(Half) atIndex:1];
                [enc setBuffer:data[layer+1] offset:0 atIndex:2];
                [enc setBytes:&columns length:sizeof(columns) atIndex:3];
                [enc dispatchThreadgroups:MTLSizeMake(columns/8,rows/8,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
                [enc endEncoding];
            }
            [cb commit];
            auto submitted=Clock::now();
            complete(cb);
            if (r>=warm) collect(samples,cb,begin,submitted);
            const auto result=(const Half *)data[3].contents;
            for (size_t i=0;i<oracle.size();++i) if (result[i]!=oracle[i])
                fail([NSString stringWithFormat:@"dense mismatch at %zu for seed %u",i,seed]);
        }
        unsigned nz=0;
        uint64_t h=14695981039346656037ULL;
        for (Half x : oracle) {
            uint16_t bits=0;
            memcpy(&bits,&x,sizeof bits);
            h=(h^bits)*1099511628211ULL;
            nz+=x!=0;
        }
        if (!nz) fail(@"dense result is zero");
        [results addObject:@{@"seed":@(seed),@"work":@(rows*MuyuDense3Coefficients),@"unit":@"mac",
             @"reference_us":@(refUs),@"checked_per_dispatch":@(oracle.size()),@"nonzero":@(nz),
             @"reference_hash":[NSString stringWithFormat:@"%016llx",(unsigned long long)h],
             @"warmup":@(warm),@"samples_us":samples}];
    }
    return @{@"case":@"dense3", @"shape":@[@64,@256,@256,@256,@128],@"weights":@"binary16_multiple_of_1_over_32",
             @"accumulation":@"float_per_layer", @"oracle":@"double_per_layer", @"setup_us":@(setup),
             @"backend":@"metal-compute", @"hmx_proven":@NO, @"seeds":results};
}
} // namespace

extern "C" int muyu_workloads_probe(int argc,char **argv) {
    @autoreleasepool {
        const bool smoke=argc==3 && !strcmp(argv[2],"--smoke");
        if (!smoke && !(argc==3 && !strcmp(argv[2],"--run"))) return 2;
        NSString *kind=@(argv[1]);
        const bool all=[kind isEqual:@"all"];
        const bool varying = smoke && [kind isEqual:@"varying"];
        if (!all && !varying && ![@[@"cpu",@"bus",@"graphics",@"dense",@"diagnostic",@"half"] containsObject:kind]) return 2;
        NSMutableDictionary *report=[@{@"version":@1,@"kind":kind,@"machine":machine(),@"smoke":@(smoke),
          @"os":[NSProcessInfo processInfo].operatingSystemVersionString,@"cpus":@([NSProcessInfo processInfo].activeProcessorCount)}
          mutableCopy];
        if (all || [kind isEqual:@"cpu"]) report[@"cpu"]=cpuTests(smoke);
        if ([kind isEqual:@"bus"]) report[@"bus"]=busTests(smoke);
        if (![kind isEqual:@"cpu"] && ![kind isEqual:@"bus"]) {
            id<MTLDevice> device=MTLCreateSystemDefaultDevice();
            if (!device) fail(@"no default Metal GPU");
            NSBundle *bundle=[NSBundle bundleForClass:device.class];
            report[@"device"]=device.name;
            report[@"driver_class"]=NSStringFromClass(device.class);
            report[@"bundle"]=bundle.bundleIdentifier ?: @"unknown";
            report[@"columns"]=@[@"encode_us",@"wall_us",@"gpu_us"];
            report[@"requested_math"]=!strcmp(getenv("TURNIP_METAL_MATH") ?: "","strict")?@"strict":@"default";
            if (all || [kind isEqual:@"graphics"]) report[@"graphics"]=graphicsTests(device,smoke);
            if ([kind isEqual:@"half"]) report[@"conversion"]=halfRange(device);
            if (varying) report[@"varying"]=varyingSmoke(device);
            if ([kind isEqual:@"diagnostic"]) report[@"diagnostic"]=denseDiagnostic(device);
            if (all || [kind isEqual:@"dense"]) report[@"dense"]=denseTest(device,smoke);
        }
        NSData *json=[NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingSortedKeys error:nil];
        if (!json || fwrite(json.bytes,1,json.length,stdout)!=json.length) fail(@"JSON");
        putchar('\n');
        return varying && ![report[@"varying"][@"exact"] boolValue] ? 1 : 0;
    }
}
#ifdef MUYU_LOADS_STANDALONE
int main(int argc,char **argv) { return muyu_workloads_probe(argc,argv); }
#endif
