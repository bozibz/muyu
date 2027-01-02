// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuMIL.h"
#include "muyu_npu_graph.h"
#include <math.h>

// The compiler writes one SSA definition per line. Accept a single NCHW
// function with explicit boundary casts and static, finite FP16 coefficients.
static NSArray *match(NSString *line, NSString *pattern) {
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:NULL];
    NSTextCheckingResult *r = [re firstMatchInString:line options:0 range:NSMakeRange(0,line.length)];
    if (!r || r.range.length != line.length) return nil;
    NSMutableArray *parts = [NSMutableArray array];
    for (NSUInteger i=1; i<r.numberOfRanges; ++i)
        [parts addObject:[line substringWithRange:[r rangeAtIndex:i]]];
    return parts;
}

static NSArray *dimensions(NSString *shape) {
    if (!shape) return nil;
    if (!shape.length) return @[];
    NSArray *items = [shape componentsSeparatedByString:@", "];
    if (items.count > 4) return nil;
    NSMutableArray *dims = [NSMutableArray array];
    for (NSString *item in items) {
        NSInteger n = item.integerValue;
        if (n < 1 || n > 4096 || ![item isEqual:@(n).stringValue]) return nil;
        [dims addObject:@(n)];
    }
    return dims;
}

static NSData *coefficients(NSString *value, NSArray *dims, NSData *file, NSUInteger *cursor) {
    if (dims.count != 1 && dims.count != 2 && dims.count != 4) return nil;
    NSUInteger count = 1;
    for (NSNumber *dim in dims) {
        count *= dim.unsignedIntegerValue;
        if (count > (dims.count == 2 ? 1048576u : 32768u)) return nil;
    }
    if ([value hasPrefix:@"["] && [value hasSuffix:@"]"] && dims.count == 1) {
        NSArray *items = [[value substringWithRange:NSMakeRange(1,value.length-2)] componentsSeparatedByString:@", "];
        if (items.count != count || count > 64) return nil;
        NSMutableData *data = [NSMutableData dataWithLength:count*2];
        for (NSUInteger i=0; i<count; ++i) {
            const char *str = [items[i] UTF8String];
            char *end;
            double x = strtod(str,&end);
            _Float16 v = (_Float16)x;
            if (end == str || *end || !isfinite(x) || (double)v != x) return nil;
            memcpy((uint8_t *)data.mutableBytes+2*i,&v,2);
        }
        return data;
    }
    NSUInteger pos = (*cursor+63) & ~(NSUInteger)63;
    NSString *expected = [NSString stringWithFormat:
        @"BLOBFILE(path = tensor<string, []>(\"@model_path/weights/weight.bin\"), offset = tensor<uint64, []>(%lu))",
        (unsigned long)pos];
    if (![value isEqual:expected] || pos+64+count*2 > file.length) return nil;
    const uint8_t *bytes = file.bytes;
    for (NSUInteger i=*cursor; i<pos; ++i) if (bytes[i]) return nil;
    uint64_t header[8] = {0x1deadbeefULL, count*2, pos+64};
    if (memcmp(bytes+pos,header,sizeof(header))) return nil;
    for (NSUInteger i=0; i<count; ++i)
        if ((bytes[pos+65+i*2] & 0x7c) == 0x7c) return nil;
    *cursor = pos+64+count*2;
    return [file subdataWithRange:NSMakeRange(pos+64,count*2)];
}

static id constant(NSString *type, NSArray *dims, NSString *value, NSData *file, NSUInteger *cursor) {
    if ([type isEqual:@"fp16"] && dims.count != 2) return coefficients(value,dims,file,cursor);
    if ([type isEqual:@"string"] && !dims.count &&
        [@[@"\"valid\"",@"\"same\"",@"\"fp16\"",@"\"fp32\""] containsObject:value]) return value;
    if ([type isEqual:@"bool"] && !dims.count && [value isEqual:@"false"]) return value;
    if (![type isEqual:@"int32"]) return nil;
    if (!dims.count && [@[@"1",@"2",@"4",@"8"] containsObject:value]) return @(value.intValue);
    if ([dims isEqual:@[@4]] && [value isEqual:@"[0, 0, 0, 0]"]) return value;
    if ([dims isEqual:@[@2]] && [value hasPrefix:@"["] && [value hasSuffix:@"]"]) {
        NSArray *v = dimensions([value substringWithRange:NSMakeRange(1,value.length-2)]);
        if (v.count == 2) return v;
    }
    return nil;
}

NSData *MuyuMILPlan(NSData *program, NSData *weights, MuyuConvPlan *plan,
                    NSString **inputName, NSString **outputName) {
    if (!plan) return nil;
    if (!program.length || program.length > 65536 || weights.length < 64 || weights.length > 131072 ||
        memchr(program.bytes,0,program.length)) return nil;
    NSString *text = [[NSString alloc] initWithData:program encoding:NSASCIIStringEncoding];
    NSArray<NSString *> *lines = [text componentsSeparatedByString:@"\n"];
    if (lines.count < 9 || lines.count > 256 || ![lines[0] isEqual:@"program(1.0)"] ||
        ![lines[1] hasPrefix:@"[buildInfo = dict<"] || ![lines[1] hasSuffix:@"})]"] ||
        ![lines[2] isEqual:@"{"] || ![lines.lastObject isEqual:@"}"]) return nil;
    NSArray *entry = match(lines[3],@"    func main<ios16>[(]tensor<fp32, \\[([0-9, ]+)\\]> ([a-zA-Z0-9_]+)[)] [{]");
    NSArray *input = dimensions(entry[0]);
    if (input.count != 4 || ![input[0] isEqual:@1]) return nil;
    NSString *current = entry[1];
    NSMutableSet *seen = [NSMutableSet setWithObject:current];
    NSMutableDictionary *values = [NSMutableDictionary dictionary], *shapes = [NSMutableDictionary dictionary];
    NSMutableDictionary *history = [NSMutableDictionary dictionary];
    NSMutableData *packed = [NSMutableData data];
    MuyuConvPlan parsed = {.inputs=[input[1] unsignedIntValue],
                           .input={[input[2] unsignedIntValue], [input[3] unsignedIntValue]}};
    if (parsed.input.height > 256 || parsed.input.width > 64 ||
        parsed.input.height * parsed.input.width > 8192) return nil;
    MuyuSpatialStage *stages = parsed.stages;
    unsigned depth=0, mask=0, blobs=0, used[MuyuDenseLimit+1] = {};
    NSUInteger cursor=64;
    BOOL started=NO, done=NO;
    for (NSUInteger line=4; line+2<lines.count; ++line) {
        if (done || lines[line].length > 4096) return nil;
        NSArray *def = match(lines[line],@"            tensor<([a-z0-9]+), \\[([0-9, ]*)\\]> ([a-zA-Z0-9_]+) = ([a-z_]+)[(](.*)[)]\\[name = tensor<string, \\[\\]>[(]\"[a-zA-Z0-9_]+\"[)](.*)\\];");
        if (!def) return nil;
        NSString *type=def[0], *name=def[2], *op=def[3], *tail=def[5];
        NSArray *dims=dimensions(def[1]);
        if (!dims || [seen containsObject:name]) return nil;
        [seen addObject:name];
        if ([op isEqual:@"const"]) {
            NSString *prefix=[NSString stringWithFormat:@", val = tensor<%@, [%@]>(",type,def[1]];
            if ([def[4] length] || tail.length <= prefix.length+1 || ![tail hasPrefix:prefix] || ![tail hasSuffix:@")"]) return nil;
            NSString *s=[tail substringWithRange:NSMakeRange(prefix.length,tail.length-prefix.length-1)];
            NSUInteger prior=cursor;
            id v=constant(type,dims,s,weights,&cursor);
            if (!v) return nil;
            blobs += cursor != prior;
            values[name]=v;
            shapes[name]=dims;
            continue;
        }
        if (tail.length || dims.count!=4 || ![dims[0] isEqual:@1]) return nil;
        NSMutableDictionary *args=[NSMutableDictionary dictionary];
        for (NSString *param in [def[4] componentsSeparatedByString:@", "]) {
            NSArray *kv=[param componentsSeparatedByString:@" = "];
            if (kv.count!=2 || args[kv[0]] || ![seen containsObject:kv[1]] || [kv[1] isEqual:name]) return nil;
            args[kv[0]]=kv[1];
        }
        NSString *x=args[@"x"];
        if (!x) return nil;
        if ([op isEqual:@"cast"]) {
            if (args.count!=2 || !args[@"dtype"] || ![current isEqual:x] ||
                ![values[args[@"dtype"]] isEqual:started ? @"\"fp32\"" : @"\"fp16\""] ||
                ![type isEqual:started ? @"fp32" : @"fp16"] ||
                ![dims isEqual:started ? shapes[current] : input]) return nil;
            if (started) done=YES;
            else { started=YES; history[name]=@0; }
        } else if (!started || ![type isEqual:@"fp16"]) return nil;
        else if ([op isEqual:@"conv"]) {
            if (depth==MuyuDenseLimit || !history[x] || args.count!=(args[@"bias"] ? 8 : 7)) return nil;
            for (NSString *key in @[@"weight",@"dilations",@"pad",@"pad_type",@"strides",@"groups"])
                if (!args[key] || !values[args[key]]) return nil;
            NSArray *shape=shapes[x], *filter=shapes[args[@"weight"]];
            NSNumber *g=values[args[@"groups"]];
            if (![g isKindOfClass:NSNumber.class] || filter.count!=4 ||
                ![values[args[@"weight"]] isKindOfClass:NSData.class]) return nil;
            unsigned groups=g.unsignedIntValue, k=[filter[2] unsignedIntValue], n=[filter[0] unsignedIntValue];
            unsigned channels=[shape[1] unsignedIntValue], h=[shape[2] unsignedIntValue], w=[shape[3] unsignedIntValue];
            BOOL same=[values[args[@"pad_type"]] isEqual:@"\"same\""];
            unsigned stride=[values[args[@"strides"]] isEqual:@[@2,@2]] ? 2 : 1;
            unsigned span=same ? 1 : k;
            if (!groups || channels!=groups*[filter[1] unsignedIntValue] || n%groups || n<8 || n>64 ||
                (k!=1 && k!=3) || ![filter[2] isEqual:filter[3]] || channels*k*k>4096 ||
                h<span || w<span || (same && k!=3) ||
                (!same && ![values[args[@"pad_type"]] isEqual:@"\"valid\""]) ||
                ![values[args[@"pad"]] isEqual:@"[0, 0, 0, 0]"] ||
                ![values[args[@"dilations"]] isEqual:@[@1,@1]] ||
                ![values[args[@"strides"]] isEqual:@[@(stride),@(stride)]] ||
                ![dims isEqual:@[@1,@(n),@((h-span)/stride+1),@((w-span)/stride+1)]]) return nil;
            unsigned src=[history[x] unsignedIntValue];
            stages[depth]=(MuyuSpatialStage){.source=src+1,.kernel=k,
                .patchFlags=(same ? MUYU_PATCH_MATCH_SIZE : 0) | (stride==2 ? MUYU_PATCH_STRIDE2 : 0)};
            used[depth+1]=used[src] | (1u<<depth);
            parsed.filters[depth++] = (MuyuConvFilter){k,n,groups,args[@"bias"] != nil};
            [packed appendData:values[args[@"weight"]]];
            if (args[@"bias"]) {
                NSData *bias=values[args[@"bias"]];
                if (![bias isKindOfClass:NSData.class] || ![shapes[args[@"bias"]] isEqual:@[@(n)]]) return nil;
                [packed appendData:bias];
            }
            if (packed.length > 65536) return nil;
            history[name]=@(depth);
        } else {
            if (!depth || !history[current]) return nil;
            MuyuSpatialStage *stage=&stages[depth-1];
            NSArray *shape=shapes[current];
            if (stage->globalPool) return nil;
            if ([op isEqual:@"add"]) {
                NSString *y=args[@"y"];
                if (!y || args.count!=2 || stage->skip || (![current isEqual:x] && ![current isEqual:y])) return nil;
                NSString *other=[current isEqual:x] ? y : x;
                if (!history[other] || [other isEqual:current] || ![shape isEqual:shapes[other]] ||
                    ![dims isEqual:shape]) return nil;
                unsigned skip=[history[other] unsignedIntValue];
                stage->skip=skip+1;
                used[depth]|=used[skip];
            } else if ([op isEqual:@"relu"]) {
                if (args.count!=1 || ![current isEqual:x] || ![dims isEqual:shape]) return nil;
                if (stage->skip) stage->skipRelu=1;
                else mask|=1u<<(depth-1);
            } else {
                BOOL avg=[op isEqual:@"avg_pool"];
                if ((!avg && ![op isEqual:@"max_pool"]) || ![current isEqual:x]) return nil;
                NSMutableDictionary *expected=[@{@"ceil_mode":@"false",@"kernel_sizes":@[shape[2],shape[3]],
                    @"pad":@"[0, 0, 0, 0]",@"pad_type":@"\"valid\"",@"strides":@[@1,@1]} mutableCopy];
                if (avg) expected[@"exclude_padding_from_average"]=@"false";
                if (args.count!=expected.count+1 || ![dims isEqual:@[@1,shape[1],@1,@1]]) return nil;
                for (NSString *key in expected)
                    if (!args[key] || ![expected[key] isEqual:values[args[key]]]) return nil;
                stage->globalPool=avg ? MUYU_POOL_GLOBAL_AVG : MUYU_POOL_GLOBAL_MAX;
            }
            [history removeObjectForKey:current];
            history[name]=@(depth);
        }
        shapes[name]=dims;
        current=name;
    }
    uint32_t header[16]={blobs,2};
    if (!done || !depth || used[depth]!=(1u<<depth)-1 || cursor!=weights.length ||
        memcmp(weights.bytes,header,sizeof(header)) ||
        ![lines[lines.count-2] isEqual:[NSString stringWithFormat:@"        } -> (%@);",current]]) return nil;
    parsed.depth = depth;
    parsed.reluMask = mask;
    parsed.output = (MuyuAneSpatial){[shapes[current][2] unsignedIntValue], [shapes[current][3] unsignedIntValue]};
    *plan = parsed;
    if (inputName) *inputName = entry[1];
    if (outputName) *outputName = current;
    return packed;
}

// Rank-two MIL linear graphs use one contiguous row per sample. Check
// both file and expanded matrix size before making private bindings.
typedef struct {
    unsigned rows, depth;
    uint32_t reluMask;
    BOOL fp32, scalarOptions;
    MuyuSpatialStage stages[MuyuDenseLimit];
} LinearLayout;

static NSArray *parseRows(NSData *program, NSData *weights, LinearLayout *layout, NSArray **widthList,
                          NSString **inputName, NSString **outputName, NSString **softmaxInput,
                          NSMutableArray *operations) {
    if (!program.length || program.length > 65536 || weights.length < 64 ||
        weights.length > 8*1024*1024 || memchr(program.bytes,0,program.length)) return nil;
    NSString *text = [[NSString alloc] initWithData:program encoding:NSASCIIStringEncoding];
    NSArray<NSString *> *lines = [text componentsSeparatedByString:@"\n"];
    if (lines.count < 9 || lines.count > 12+5*MuyuDenseLimit || ![lines[0] isEqual:@"program(1.0)"] ||
        ![lines[1] hasPrefix:@"[buildInfo = dict<"] || ![lines[1] hasSuffix:@"})]"] ||
        ![lines[2] isEqual:@"{"] || ![lines.lastObject isEqual:@"}"]) return nil;
    NSArray *entry = match(lines[3], @"    func main<ios16>[(]tensor<(fp16|fp32), \\[([0-9, ]+)\\]> ([a-zA-Z0-9_]+)[)] [{]");
    NSArray *shape = dimensions(entry[1]);
    if (shape.count != 2 || [shape[0] unsignedIntValue] > 256) return nil;
    BOOL fp32 = [entry[0] isEqual:@"fp32"], half = !fp32, ended = NO;
    NSNumber *rows = shape[0];
    NSString *current = entry[2], *logits = nil;
    NSMutableSet *seen = [NSMutableSet setWithObject:current], *used = [NSMutableSet set];
    NSMutableDictionary *data = [NSMutableDictionary dictionary], *dims = [NSMutableDictionary dictionary];
    NSMutableDictionary *scalars = [NSMutableDictionary dictionary];
    NSDictionary *modes = @{@"\"EXACT\"":@(MUYU_GELU_EXACT), @"\"TANH_APPROXIMATION\"":@(MUYU_GELU_TANH),
                            @"\"SIGMOID_APPROXIMATION\"":@(MUYU_GELU_SIGMOID)};
    NSMutableArray *widths = [NSMutableArray arrayWithObject:shape[1]], *params = [NSMutableArray array];
    MuyuSpatialStage stages[MuyuDenseLimit] = {};
    NSUInteger cursor = 64, expandedMatrices = 0;
    unsigned mask = 0, depth = 0;
    for (NSUInteger i=4; i+2<lines.count; ++i) {
        if (ended || lines[i].length > 4096) return nil;
        NSArray *def = match(lines[i], @"            tensor<(fp16|fp32|string|int32), \\[([0-9, ]*)\\]> ([a-zA-Z0-9_]+) = "
            @"(const|linear|relu|gelu|cast|softmax)[(]([^()]*)[)]\\[name = tensor<string, \\[\\]>[(]\"([a-zA-Z0-9_]+)\"[)](.*)\\];");
        if (!def) return nil;
        NSString *type = def[0], *name = def[2], *op = def[3], *args = def[4], *tail = def[6];
        NSArray *out = dimensions(def[1]);
        BOOL cast = [op isEqual:@"cast"];
        if (!out || [seen containsObject:name] ||
            (cast ? !match(def[5],@"cast_[0-9]+") : ![name isEqual:def[5]])) return nil;
        [seen addObject:name];
        if ([op isEqual:@"const"]) {
            NSString *prefix = [NSString stringWithFormat:@", val = tensor<%@, [%@]>(",type,def[1]];
            if (args.length || ![tail hasPrefix:prefix] || ![tail hasSuffix:@")"] ||
                tail.length <= prefix.length+1) return nil;
            NSString *value = [tail substringWithRange:NSMakeRange(prefix.length,tail.length-prefix.length-1)];
            if (!out.count) {
                if ([type isEqual:@"string"]) {
                    if (!modes[value] && ![value isEqual:@"\"fp16\""] && ![value isEqual:@"\"fp32\""]) return nil;
                } else if (![type isEqual:@"int32"] || ![value isEqual:@"-1"]) return nil;
                scalars[name] = value;
            } else {
                if (![type isEqual:@"fp16"] || out.count>2 || ![value hasPrefix:@"BLOBFILE("]) return nil;
                NSData *blob = coefficients(value,out,weights,&cursor);
                if (!blob) return nil;
                if (operations) [operations addObject:@{@"op":op, @"name":name, @"shape":out,
                    @"offset":@(cursor-blob.length-64)}];
                data[name] = blob;
                dims[name] = out;
            }
            continue;
        }
        if (tail.length || out.count != 2 || ![rows isEqual:out[0]]) return nil;
        if (cast) {
            NSArray *edges = match(args,@"dtype = ([a-zA-Z0-9_]+), x = ([a-zA-Z0-9_]+)");
            if (!fp32 || !edges || ![current isEqual:edges[1]] || ![shape isEqual:out] ||
                (half && !depth) || ![type isEqual:half ? @"fp32" : @"fp16"] ||
                ![scalars[edges[0]] isEqual:half ? @"\"fp32\"" : @"\"fp16\""]) return nil;
            [used addObject:edges[0]];
            ended = half;
            half = !half;
        } else if (!half || logits || ![type isEqual:@"fp16"]) {
            return nil;
        } else if ([op isEqual:@"softmax"]) {
            NSArray *edges = match(args,@"axis = ([a-zA-Z0-9_]+), x = ([a-zA-Z0-9_]+)");
            if (!depth || !edges || ![scalars[edges[0]] isEqual:@"-1"] || ![current isEqual:edges[1]] ||
                ![shape isEqual:out]) return nil;
            [used addObject:edges[0]];
            logits = current;
        } else if ([op isEqual:@"relu"] || [op isEqual:@"gelu"]) {
            if (!depth || (mask & (1u << (depth-1))) || stages[depth-1].gelu || ![out isEqual:shape]) return nil;
            if ([op isEqual:@"relu"]) {
                if (![args isEqual:[@"x = " stringByAppendingString:current]]) return nil;
                if (operations) [operations addObject:@{@"op":op, @"name":name, @"shape":out,
                    @"inputs":@{@"x":current}}];
                mask |= 1u << (depth-1);
            } else {
                NSArray *edges = match(args,@"mode = ([a-zA-Z0-9_]+), x = ([a-zA-Z0-9_]+)");
                if (!edges || ![current isEqual:edges[1]] || !scalars[edges[0]]) return nil;
                stages[depth-1].gelu = [modes[scalars[edges[0]]] unsignedIntValue];
                if (!stages[depth-1].gelu) return nil;
                [used addObject:edges[0]];
            }
        } else {
            NSArray *edges = match(args, @"bias = ([a-zA-Z0-9_]+), weight = ([a-zA-Z0-9_]+), x = ([a-zA-Z0-9_]+)");
            if (!edges || depth >= MuyuDenseLimit || ![current isEqual:edges[2]] ||
                ![dims[edges[0]] isEqual:@[out[1]]] || ![dims[edges[1]] isEqual:@[out[1],shape[1]]]) return nil;
            if (operations) [operations addObject:@{@"op":op, @"name":name, @"shape":out,
                @"inputs":@{@"x":current,@"weight":edges[1],@"bias":edges[0]}}];
            expandedMatrices += [data[edges[1]] length];
            if (expandedMatrices > 8*1024*1024) return nil;
            // Each graph binding must own a disjoint range, even when MIL
            // references the same constant in multiple layers.
            for (NSString *key in @[edges[1],edges[0]]) {
                NSData *v = data[key];
                [params addObject:[used containsObject:key] ? [v mutableCopy] : v];
                [used addObject:key];
            }
            [widths addObject:out[1]];
            stages[depth++].kernel = 1;
        }
        current = name;
        shape = out;
    }
    uint32_t header[16] = {(uint32_t)data.count,2};
    if (!depth || ended != fp32 || used.count != data.count + scalars.count || cursor != weights.length ||
        memcmp(weights.bytes,header,sizeof(header)) ||
        ![lines[lines.count-2] isEqual:[NSString stringWithFormat:@"        } -> (%@);",current]]) return nil;
    *layout = (LinearLayout){.rows=rows.unsignedIntValue, .depth=depth, .reluMask=mask,
                             .fp32=fp32, .scalarOptions=scalars.count!=0};
    memcpy(layout->stages,stages,sizeof(stages));
    *widthList = widths;
    if (inputName) *inputName = entry[2];
    if (outputName) *outputName = current;
    if (softmaxInput) *softmaxInput = logits;
    return params;
}

NSArray<NSData *> *MuyuMILReadDense3(NSData *program, NSData *weights, NSString **inputName, NSString **outputName) {
    return MuyuMILReadDense3Graph(program,weights,inputName,outputName,NULL);
}

NSArray<NSData *> *MuyuMILReadDense3Graph(NSData *program, NSData *weights, NSString **inputName,
                                          NSString **outputName, NSArray<NSDictionary *> **operations) {
    LinearLayout layout;
    NSArray *widths = nil;
    NSString *x = nil, *y = nil;
    NSMutableArray *ops=operations ? [NSMutableArray array] : nil;
    NSArray *params = parseRows(program,weights,&layout,&widths,&x,&y,NULL,ops);
    if (!params || layout.scalarOptions || layout.fp32 || layout.depth!=3 || layout.rows!=64 ||
        layout.reluMask!=3 || ![widths isEqual:@[@256,@256,@256,@128]] || x.length>100 || y.length>100)
        return nil;
    if (inputName) *inputName=x;
    if (outputName) *outputName=y;
    if (operations) *operations=[ops copy];
    return params;
}

#ifndef MUYU_MIL_PARSER_ONLY
static MuyuDensePair *linearProgram(NSData *program, NSData *weights, NSError **error) {
    LinearLayout layout;
    NSArray *widths = nil;
    NSString *logits = nil;
    NSArray *params = parseRows(program,weights,&layout,&widths,NULL,NULL,&logits,nil);
    if (!params) return nil;
    MuyuDensePair *pair = [[MuyuDensePair alloc] initWithRows:layout.rows widths:widths
        reluMask:layout.reluMask residuals:layout.stages error:NULL];
    // Keep the existing 1x1 lowering for shapes outside the native row ABI.
    if (!pair && !layout.scalarOptions) {
        pair = [[MuyuDensePair alloc] initWithHeight:layout.rows width:1
            stages:layout.stages widths:widths reluMask:layout.reluMask error:error];
        pair.rowVector = YES;
    }
    pair.fp32Surfaces = layout.fp32;
    pair.softmaxInput = logits;
    return [pair setWeightData:params error:error] ? pair : nil;
}

MuyuDensePair *MuyuLoadMILData(NSData *program, NSData *weights, NSError **error) {
    MuyuConvPlan plan;
    NSData *packed = MuyuMILPlan(program, weights, &plan, NULL, NULL);
    if (!packed) return linearProgram(program, weights, error);
    NSMutableArray *widths = [NSMutableArray arrayWithObject:@(plan.inputs)], *data = [NSMutableArray array];
    NSUInteger pos = 0;
    for (unsigned i = 0; i < plan.depth; ++i) {
        MuyuConvFilter f = plan.filters[i];
        unsigned channels = [widths[MuyuStageInput(plan.stages, i)] unsignedIntValue];
        unsigned cols = channels * f.kernel * f.kernel, local = cols / f.groups;
        NSMutableData *matrix = [NSMutableData dataWithLength:2*f.outputs*cols];
        for (unsigned c = 0; c < f.outputs; ++c)
            memcpy((uint8_t *)matrix.mutableBytes + 2*(c*cols + c/(f.outputs/f.groups)*local),
                   (const uint8_t *)packed.bytes + pos + 2*c*local, 2*local);
        pos += 2*f.outputs*local;
        NSData *bias = f.bias ? [packed subdataWithRange:NSMakeRange(pos,2*f.outputs)] :
                               [NSMutableData dataWithLength:2*f.outputs];
        if (f.bias) pos += 2*f.outputs;
        [data addObjectsFromArray:@[matrix,bias]];
        [widths addObject:@(f.outputs)];
    }
    MuyuDensePair *pair = [[MuyuDensePair alloc] initWithHeight:plan.input.height width:plan.input.width
        stages:plan.stages widths:widths reluMask:plan.reluMask error:error];
    return [pair setWeightData:data error:error] ? pair : nil;
}

#endif

BOOL MuyuMILMatchesPlan(NSData *program, NSData *weights, const MuyuConvPlan *compiled,
                        NSString *input, NSString *output, NSData *coefficients) {
    if (!compiled) return NO;
    MuyuConvPlan plan;
    NSString *x = nil, *y = nil;
    NSData *packed = MuyuMILPlan(program, weights, &plan, &x, &y);
    if (!packed || ![packed isEqualToData:coefficients] || ![input isEqual:x] || ![output isEqual:y] ||
        plan.inputs != compiled->inputs || plan.depth != compiled->depth || plan.reluMask != compiled->reluMask ||
        plan.input.height != compiled->input.height || plan.input.width != compiled->input.width ||
        plan.output.height != compiled->output.height || plan.output.width != compiled->output.width) return NO;
    for (unsigned i = 0; i < plan.depth; ++i) {
        MuyuConvFilter a = plan.filters[i], b = compiled->filters[i];
        MuyuSpatialStage s = plan.stages[i], t = compiled->stages[i];
        if (a.kernel != b.kernel || a.outputs != b.outputs || a.groups != b.groups || a.bias != b.bias ||
            MuyuStageInput(plan.stages, i) != MuyuStageInput(compiled->stages, i) ||
            s.kernel != t.kernel || s.patchFlags != t.patchFlags || s.poolAfter != t.poolAfter ||
            s.skip != t.skip || s.skipRelu != t.skipRelu || s.globalPool != t.globalPool) return NO;
    }
    return YES;
}
