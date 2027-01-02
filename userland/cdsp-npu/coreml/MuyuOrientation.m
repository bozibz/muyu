// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuOrientation.h"
#import <IOSurface/IOSurface.h>
#import <IOSurface/IOSurfaceObjC.h>
#import "MuyuSequenceStem.h"
#import "MuyuAneProgram.h"

static BOOL stringAt(const uint8_t *cmd, unsigned size, unsigned offset, const char *name) {
    size_t n = strlen(name)+1;
    return offset >= 136 && offset < size && n <= size-offset && !memcmp(cmd+offset, name, n);
}

static NSArray *procedures(NSData *asset, unsigned classes) {
    if (asset.length < 32 || asset.length > 32*1024*1024) return nil;
    const uint8_t *cmd = asset.bytes;
    uint32_t h[8];
    memcpy(h, cmd, 32);
    if (h[0] != 0xbeefface || h[1] != 128 || h[2] != 9 || h[3] != 2 ||
        h[4] > 512 || h[5] > asset.length-32 || h[5] > 512*1024) return nil;
    cmd += 32;
    unsigned left = h[5], count = 0;
    NSMutableArray<NSNumber *> *widths = [NSMutableArray array];
    for (unsigned i = 0; i < h[4]; ++i) {
        uint32_t t[34];
        if (left < 8) return nil;
        memcpy(t, cmd, 8);
        unsigned size = t[1];
        if (size < 8 || size > left) return nil;
        if (t[0] == 4) {
            if (size < sizeof(t)) return nil;
            memcpy(t, cmd, sizeof(t));
            if (t[2] == 4) {
                if (size != 2248 || t[3] != 554 || widths.count >= 22 || count) return nil;
                const char *s = (const char *)cmd + size - 16;
                if (!memchr(s, 0, 16) || strncmp(s, "main_ane_", 9)) return nil;
                unsigned w = (unsigned)strtoul(s+9, NULL, 10);
                char name[32];
                snprintf(name, sizeof(name), "main_ane_%u", w);
                if (strcmp(s, name) || w < 128 || w > 2816 || w % (w > 1024 ? 256 : 64) ||
                    [widths containsObject:@(w)]) return nil;
                [widths addObject:@(w)];
            } else {
                if (widths.count != 22 || count >= 66 || t[2] != 3 || t[3] != 842 || t[4] != 3) return nil;
                unsigned w = widths[count/3].unsignedIntValue, j = count%3;
                char proc[32];
                snprintf(proc, sizeof(proc), "main_ane_%u", w);
                const char *features[] = {"img_input", "pe_pe_to_fp16", "output_label_prob_map_ane"};
                unsigned shape[][6] = {{5,4,1,32,w,1}, {5,1,5000,1,128,1}, {5,1,4,w/4,classes,1}};
                unsigned row = j == 0 ? 2*w : j == 1 ? 256 : classes == 34 ? 128 : 896;
                unsigned plane = row * shape[j][3], sample = plane * shape[j][2];
                uint64_t strides[] = {sample, plane, row, 2, sample};
                if (t[5] != (j == 2 ? 2u : 1u) || !stringAt(cmd,size,t[6],proc) ||
                    !stringAt(cmd,size,t[8],j == 2 ? "output_label_prob_map_ane@output" : features[j]) ||
                    !stringAt(cmd,size,t[31],features[j]) || memcmp(t+9,shape[j],sizeof(shape[j])) ||
                    memcmp(t+20,strides,sizeof(strides)) || t[30] != 1 ||
                    t[32] != sample * shape[j][1] || t[33]) return nil;
                ++count;
            }
        }
        left -= size;
        cmd += size;
    }
    return !left && count == 66 ? [widths copy] : nil;
}

@implementation MuyuOrientation {
    NSArray *_layers, *_matrices, *_filters, *_norms;
}
+ (instancetype)modelWithAsset:(NSData *)asset mil:(NSData *)mil weights:(NSData *)blob {
    // This shared HWX contains only output.3, before the CPU recurrent layers.
    // Pin the complete command table and packed constants for this revision.
    if (asset.length == 3751936 && MuyuSequenceAssetMatches(asset,
        "5814b142eda663383297acd64e355b5193d867b9c36c130a7a89c9f346e417cc")) {
        NSArray *layers = MuyuDecodeCJStem(mil,blob);
        if (!layers) return nil;
        MuyuOrientation *model = [[self alloc] init];
        NSMutableArray *widths = [NSMutableArray array];
        for (unsigned i=0; i<MuyuAneCJCount; ++i) [widths addObject:@(muyu_ane_cj_width(i))];
        model->_classes = MuyuAneCJChannels;
        model->_widths = [widths copy];
        model->_layers = layers;
        return model;
    }
    unsigned classes;
    if (MuyuSequenceAssetMatches(mil,"87cf3761a11051774ab1763ed52d43244c14fe9c3b9e93afbbd023ba7afddceb") &&
        MuyuSequenceAssetMatches(blob,"678efc2a2420afcd217decf695d874ac7cc6a1a7462bd5cd723d43b183104933")) classes = 34;
    else if (MuyuSequenceAssetMatches(mil,"6f52fb4383011d8684a094990303ce8c822e63c28a6d9a1301eb5793e206b65e") &&
        MuyuSequenceAssetMatches(blob,"08d04864c5864904fcc9aa85274b24630f67eae27c21b6abd62b37c60cbaf0f9")) classes = 439;
    else return nil;
    NSArray *widths = procedures(asset,classes);
    if (!widths) return nil;
    NSDictionary *norms = nil, *weights = MuyuDecodeSequenceWeights(mil, blob, &norms);
    if (weights.count != 82 || norms.count != 8) return nil;
    NSMutableArray *layers = [NSMutableArray array];
    for (unsigned i = 0; i < 22; ++i) {
        id t = weights[[NSString stringWithFormat:@"const_%u_to_fp160", i]];
        if (!t) return nil;
        [layers addObject:t];
    }
    NSMutableArray *matrices = [NSMutableArray array], *filters = [NSMutableArray array];
    NSMutableArray *ordered = [NSMutableArray array];
    NSString *text = [[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        if ([line containsString:@" = layer_norm("]) {
            NSString *name = [[line componentsSeparatedByString:@" = "][0] componentsSeparatedByString:@" "].lastObject;
            if (!norms[name]) return nil;
            [ordered addObject:norms[name]];
        }
    }
    NSArray *ids = @[@21,@41,@61,@7];
    NSMutableArray *names = [NSMutableArray arrayWithObject:@"transformer_projection"];
    for (unsigned i = 0; i < 4; ++i) {
        for (NSString *part in @[@"attn_key",@"attn_query",@"attn_value",@"attn_proj",@"mlp_0",@"mlp_2"])
            [names addObject:[NSString stringWithFormat:@"transformer_encoder_transformer_%u_%@", i, part]];
        id f = weights[[NSString stringWithFormat:@"weight_%@_to_fp160", ids[i]]];
        if (!f || f != weights[[NSString stringWithFormat:@"weight_%@_to_fp161", ids[i]]]) return nil;
        [filters addObject:f];
    }
    [names addObject:@"final_layer"];
    for (NSString *name in names) {
        id w = weights[[name stringByAppendingString:@"_weight_to_fp160"]];
        id b = weights[[name stringByAppendingString:@"_bias_to_fp160"]];
        if (!w || !b) return nil;
        [matrices addObject:@[w,b]];
    }
    if (ordered.count != 8) return nil;
    MuyuOrientation *model = [[self alloc] init];
    model->_classes = classes;
    model->_widths = widths;
    model->_layers = [layers copy];
    model->_matrices = [matrices copy];
    model->_filters = [filters copy];
    model->_norms = [ordered copy];
    return model;
}

- (NSData *)evaluateImages:(NSData *)images positions:(NSData *)positions procedure:(unsigned)procedure
                     batch:(struct MuyuNpuBatch **)batch error:(NSError **)error {
    if (procedure >= _widths.count) return nil;
    if (_classes == MuyuAneCJChannels) {
        if (positions || images.length != muyu_ane_cj_bytes(procedure,0)) return nil;
        unsigned width = muyu_ane_cj_width(procedure);
        unsigned pitch = (unsigned)images.length / 128;
        NSMutableData *out = [NSMutableData dataWithLength:muyu_ane_cj_bytes(procedure,1)];
        for (unsigned n=0; n<4; ++n) @autoreleasepool {
            NSMutableData *sample = [NSMutableData dataWithLength:64*width];
            for (unsigned y=0; y<32; ++y)
                memcpy((uint8_t *)sample.mutableBytes+y*2*width,
                       (const uint8_t *)images.bytes+(32*n+y)*pitch,2*width);
            NSData *features = MuyuCJStem(sample,width,_layers,batch,error);
            if (features.length != (width/4)*384) return nil;
            memcpy((uint8_t *)out.mutableBytes+n*(out.length/4),features.bytes,features.length);
        }
        return out;
    }
    if (positions.length != 1280000) return nil;
    unsigned w = [_widths[procedure] unsignedIntValue], bytes = 64*w, rows = w/4;
    if (images.length != 4*bytes) return nil;
    unsigned stride = _classes == 34 ? 128 : 896;
    NSMutableData *output = [NSMutableData dataWithLength:4 * rows * stride];
    uint8_t *dst = output.mutableBytes;
    for (unsigned n = 0; n < 4; ++n) @autoreleasepool {
        NSData *input = [images subdataWithRange:NSMakeRange(n*bytes,bytes)];
        NSData *stem = MuyuSequenceStem(input,w,_layers,batch,error);
        if (!stem) return nil;
        NSData *result = MuyuSequenceEncode(stem,positions,_matrices,_filters,_norms,batch,error);
        if (result.length != rows * 2 * _classes) return nil;
        for (unsigned t = 0; t < rows; ++t)
            memcpy(dst + (n*rows+t)*stride, (const uint8_t *)result.bytes+t*2*_classes, 2*_classes);
    }
    return output;
}
@end

static NSData *readOrientationInput(IOSurface *s, unsigned bytes) {
    if ([s lockWithOptions:kIOSurfaceLockReadOnly seed:NULL]) return nil;
    const void *base = s.baseAddress;
    NSData *data = base ? [NSData dataWithBytes:base length:bytes] : nil;
    return [s unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL] ? nil : data;
}

// The CJ model omits the position port between the image and output.
// Consume every send right, including partial deliveries and stale jobs.
uint64_t MuyuConsumeSequenceJob(MuyuOrientation *model, MuyuAneImageJob *job, uint64_t program,
                            unsigned proc, struct MuyuNpuBatch **batch, BOOL (^beginWrite)(void)) {
    if (!job) return 0;
    BOOL cj = model.classes == MuyuAneCJChannels;
    unsigned last = cj ? 1 : 2;
    BOOL ok = model && proc < model.widths.count && muyu_ane_image_job_valid(job,program,last);
    IOSurface *views[3] = {};
    for (unsigned i = 0; i <= last && ok; ++i) {
        IOSurface *s = (__bridge_transfer IOSurface *)IOSurfaceLookupFromMachPort(i ? job->outputs[i-1] : job->input);
        unsigned bytes = muyu_ane_orient_bytes(proc,i,model.classes);
        unsigned w = cj ? muyu_ane_cj_width(proc) : muyu_ane_orient_width(proc);
        unsigned cols = i == 0 ? w : cj ? 192 : i == 1 ? 128 : model.classes;
        unsigned rows = i == 0 ? 128 : cj ? 4*((w+3)/4) : i == 1 ? 5000 : w;
        BOOL flat = s.pixelFormat == 'L008' && s.width == bytes && s.height == 1 &&
                    s.bytesPerElement == 1 && s.bytesPerRow == bytes;
        BOOL half = s.pixelFormat == 'L00h' && s.width == cols && s.height == rows &&
                    s.bytesPerElement == 2 && s.bytesPerRow == bytes/rows;
        ok = s && s.surfaceID && !s.planeCount && s.allocationSize >= bytes && (flat || half);
        for (unsigned j = 0; j < i; ++j)
            if (views[j].surfaceID == s.surfaceID) ok = NO;
        views[i] = s;
    }
    for (unsigned i = 0; i <= MuyuAneImageOutputs; ++i) {
        mach_port_t *port = i ? &job->outputs[i-1] : &job->input;
        if (*port && mach_port_deallocate(mach_task_self(),*port) != KERN_SUCCESS) ok = NO;
        *port = 0;
    }
    if (!ok) return 0;
    NSData *images = readOrientationInput(views[0],muyu_ane_orient_bytes(proc,0,model.classes));
    NSData *positions = cj ? nil : readOrientationInput(views[1],muyu_ane_orient_bytes(proc,1,model.classes));
    uint64_t before = MuyuDensePair.hmxCalls;
    NSData *out = [model evaluateImages:images positions:positions procedure:proc batch:batch error:NULL];
    uint64_t calls = MuyuDensePair.hmxCalls - before;
    IOSurface *dest = views[last];
    if (!calls || out.length != muyu_ane_orient_bytes(proc,last,model.classes) || [dest lockWithOptions:0 seed:NULL]) return 0;
    void *dst = dest.baseAddress;
    if (dst && beginWrite && !beginWrite()) dst = NULL;
    if (dst) memcpy(dst,out.bytes,out.length);
    return [dest unlockWithOptions:0 seed:NULL] || !dst ? 0 : calls;
}
