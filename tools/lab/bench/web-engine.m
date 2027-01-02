// SPDX-License-Identifier: BSD-2-Clause-Patent
// A local harness for an existing, hash-pinned pair of benchmark files.
// It never loads the site UI, a URL, a submission ticket or a user profile.
#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#import <CommonCrypto/CommonDigest.h>
#include <unistd.h>

static NSString *pinnedScript(NSString *name, NSString *hash) {
    NSData *file = [NSData dataWithContentsOfFile:name];
    if (!file.length || file.length > 256*1024) return nil;
    unsigned char sum[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(file.bytes, (CC_LONG)file.length, sum);
    NSMutableString *actual = [NSMutableString string];
    for (size_t i=0; i<sizeof(sum); ++i) [actual appendFormat:@"%02x", sum[i]];
    if (![actual isEqualToString:hash]) return nil;
    NSString *text = [[NSString alloc] initWithData:file encoding:NSUTF8StringEncoding];
    if (!text || [text rangeOfString:@"</script" options:NSCaseInsensitiveSearch].location != NSNotFound) return nil;
    return text;
}

static NSString *page(NSString *mode) {
    NSString *rules = pinnedScript(@"scoreRules.c4a3d002b2b2.js",
        @"c4a3d002b2b2726f85bdcc87b4a5bd15f0ef89444f541cd504b1268b833205ed");
    NSString *engine = pinnedScript(@"benchEngine.708b7921b103.js",
        @"708b7921b1034285abbbbd3ce10b94a952219ff51dc3ca78b1ca52ded7a58f1d");
    if (!rules || !engine) return nil;
    NSString *head = @"<!doctype html><html lang=zh-CN><meta charset=utf-8>"
      "<meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'; base-uri 'none';"
      " form-action 'none'; connect-src 'none'; img-src 'none'; font-src 'none'; object-src 'none';"
      " frame-src 'none'; worker-src blob:; child-src blob:; script-src 'unsafe-inline' 'wasm-unsafe-eval' blob:;"
      " style-src 'unsafe-inline'\">"
      "<style>body{background:#102d3a;color:#f6fafc;margin:24px;font:15px system-ui}"
      "small{color:#92d8c9}strong{font-size:19px;font-weight:600}header{display:flex;align-items:center;"
      "justify-content:space-between;margin-bottom:12px}progress{width:100%;accent-color:#43c8ae}"
      "canvas{display:block;margin:14px auto 6px;background:#112733;border-radius:8px;width:640px;height:400px}"
      "footer{margin-top:12px;color:#c0dbe2}</style><body>"
      "<header><strong id=title>载入本地测试</strong><small id=p>MUYU · WKWebView</small></header>"
      "<progress id=bar max=100 value=0></progress><canvas id=target width=640 height=400></canvas>"
      "<footer>UniXNU Bench v2.8　·　离线测量　·　不提交成绩</footer><script>";
    NSString *runner = @"';const $=id=>document.getElementById(id);"
      "const emit=x=>webkit.messageHandlers.trial.postMessage(JSON.stringify(x));"
      "const error=e=>emit({event:'failure',message:String(e?.message||e).slice(0,250)});"
      "addEventListener('unhandledrejection',e=>error(e.reason));"
      "addEventListener('securitypolicyviolation',e=>error('blocked '+e.effectiveDirective));"
      "(async()=>{const E=globalThis.UniXNUEngine;const cpu=navigator.hardwareConcurrency;"
      "const demo=document.createElement('canvas');const gl=demo.getContext('webgl2');"
      "const ext=gl?.getExtension('WEBGL_debug_renderer_info');"
      "const model=gl?gl.getParameter(ext?ext.UNMASKED_RENDERER_WEBGL:gl.RENDERER):'';"
      "const meta={mode,engine:E.BENCH_VERSION,cores:cpu,secure:!!isSecureContext,"
      "crypto:!!self.crypto?.subtle,wasm:typeof WebAssembly==='object',gpuName:model,webgl:!!gl};"
      "gl?.getExtension('WEBGL_lose_context')?.loseContext();"
      "emit({event:'ready',meta});"
      "if(mode==='preflight'){const src='self.onmessage=()=>postMessage(['+"
      "'!!self.crypto?.subtle,WebAssembly.validate(new Uint8Array([0,97,115,109,1,0,0,0]))])';"
      "const url=URL.createObjectURL(new Blob([src],{type:'application/javascript'}));"
      "const w=new Worker(url);w.onerror=error;w.onmessage=e=>{w.terminate();URL.revokeObjectURL(url);"
      "emit({event:'preflight',meta,worker:e.data})};w.postMessage('check');return}"
      "const begin=performance.now();const result=await E.executeBenchmark(mode,{cores:cpu,"
      "gpuName:model,gpuBackend:gl?'WebGL2':'None',getGpuCanvas:()=>$('target'),"
      "onProgress:s=>{$('bar').value=s.pct;$('p').textContent=s.pct+'%';$('title').textContent=s.stepZh},"
      "onStepDone:(s,m)=>emit({event:'step',key:s.key,value:m.value,unit:m.unit,score:m.score})});"
      "if(result.proofHash)throw Error('unexpected network record');"
      "emit({event:'complete',meta,elapsed_ms:performance.now()-begin,"
      "scores:result.scores,diagnostics:result.diagnostics});})().catch(error)</script></body></html>";
    return [@[head, rules, @"\n</script><script>",engine,@"\n</script><script>const mode='",mode,runner]
              componentsJoinedByString:@""];
}

@interface LocalEngine : NSObject <NSApplicationDelegate,NSWindowDelegate,WKScriptMessageHandler,WKNavigationDelegate>
@property (nonatomic,strong) WKWebView *web;
@property (nonatomic,strong) NSWindow *window;
@property (nonatomic,copy) NSString *pageText;
@property (nonatomic,copy) NSString *mode;
@property (nonatomic,strong) NSURL *base;
@property (nonatomic,strong) NSMutableSet<NSString *> *steps;
@property (nonatomic,assign) BOOL ended;
@property (nonatomic,assign) BOOL loaded;
@property (nonatomic,assign) int result;
@end

@implementation LocalEngine
- (void)stop:(int)status {
    if (_ended) return;
    _ended = YES;
    _result = status;
    [_web stopLoading];
    [_web.configuration.userContentController removeScriptMessageHandlerForName:@"trial"];
    [_window orderOut:nil];
    [NSApp stop:nil];
    NSEvent *event=[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0
                                     timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
    if (event) [NSApp postEvent:event atStart:NO];
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)msg {
    (void)controller;
    if (_ended) return;
    if (msg.webView != _web || !msg.frameInfo.mainFrame || ![msg.body isKindOfClass:NSString.class] ||
        [msg.body length]>128*1024) { [self stop:6];return; }
    NSData *buf=[msg.body dataUsingEncoding:NSUTF8StringEncoding];
    NSDictionary *d=[NSJSONSerialization JSONObjectWithData:buf options:0 error:nil];
    if (![d isKindOfClass:NSDictionary.class]) { [self stop:6];return; }
    NSString *e=d[@"event"];
    if ([e isEqual:@"ready"]) {
        fprintf(stderr,"WK ready v2.8\n");
    } else if ([e isEqual:@"step"]) {
        NSString *key=d[@"key"];
        if (![key isKindOfClass:NSString.class] || [_steps containsObject:key] || _steps.count>=30 ||
            ![d[@"value"] isKindOfClass:NSNumber.class] || !([d[@"value"] doubleValue]>0)) {
            [self stop:7];return;
        }
        [_steps addObject:key];
        fprintf(stderr,"WK step %zu %s\n",(size_t)_steps.count,key.UTF8String);
    } else if ([e isEqual:@"complete"] || [e isEqual:@"preflight"]) {
        NSDictionary *meta=d[@"meta"];
        BOOL pre=[_mode isEqual:@"preflight"];
        NSDictionary *counts=@{@"overall":@30,@"cpu_single":@11,@"cpu_multi":@7,@"memory":@6,@"gpu":@6,@"extreme":@6};
        BOOL accepted=[meta[@"engine"] isEqual:@"v2.8"] && [meta[@"mode"] isEqual:_mode] &&
            [meta[@"cores"] integerValue]>0 && [meta[@"cores"] integerValue]<=96;
        if (pre) {
            NSArray *features=@[@YES,@YES];
            accepted=accepted && [e isEqual:@"preflight"] && [d[@"worker"] isEqual:features] && [meta[@"webgl"] boolValue];
        } else {
            NSDictionary *all=d[@"scores"][@"subtests"];
            accepted=accepted && [e isEqual:@"complete"] && _steps.count==[counts[_mode] unsignedIntegerValue] &&
                [all isKindOfClass:NSDictionary.class] && [_steps isEqualToSet:[NSSet setWithArray:all.allKeys]];
        }
        if (fwrite(buf.bytes,1,buf.length,stdout)!=buf.length) accepted=NO;
        putchar('\n');fflush(stdout);
        [self stop:accepted?0:8];
    } else {
        fprintf(stderr,"WK trial failed: %.250s\n",[[d[@"message"] description] UTF8String] ?: "invalid event");
        [self stop:9];
    }
}
- (void)webView:(WKWebView *)view decidePolicyForNavigationAction:(WKNavigationAction *)action
 decisionHandler:(void (^)(WKNavigationActionPolicy))decision {
    NSURL *url=action.request.URL;
    BOOL ok=view==_web && !_loaded && action.targetFrame.mainFrame &&
        (url.isFileURL ? [url isEqual:_base] : [url.absoluteString isEqual:@"about:blank"]);
    if (ok) _loaded=YES;
    decision(ok?WKNavigationActionPolicyAllow:WKNavigationActionPolicyCancel);
    if (!ok) [self stop:10];
}
- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)nav withError:(NSError *)err {
    (void)webView;(void)nav;fprintf(stderr,"WK load %ld\n",(long)err.code);[self stop:11];
}
- (void)webView:(WKWebView *)view didFailNavigation:(WKNavigation *)navigation withError:(NSError *)err {
    (void)view;(void)navigation;fprintf(stderr,"WK page %ld\n",(long)err.code);[self stop:12];
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)view { (void)view;[self stop:13]; }
- (void)windowWillClose:(NSNotification *)note { (void)note;[self stop:14]; }
- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    _steps=[NSMutableSet set];
    WKWebViewConfiguration *cfg=[WKWebViewConfiguration new];
    cfg.websiteDataStore=[WKWebsiteDataStore nonPersistentDataStore];
    [cfg.userContentController addScriptMessageHandler:self name:@"trial"];
    NSRect rect=NSMakeRect(0,0,688,545);
    _web=[[WKWebView alloc] initWithFrame:rect configuration:cfg];
    _web.navigationDelegate=self;
    _web.allowsBackForwardNavigationGestures=NO;
    if (![_mode isEqual:@"preflight"]) {
        _window=[[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable
                                             backing:NSBackingStoreBuffered defer:NO];
        _window.title=@"Muyu  ·  离线性能测试";
        _window.releasedWhenClosed=NO;
        _window.delegate=self;
        _window.contentView=_web;
        [_window center];
        [_window orderFrontRegardless];
    }
    _base=[NSURL fileURLWithPath:NSFileManager.defaultManager.currentDirectoryPath isDirectory:YES];
    [_web loadHTMLString:_pageText baseURL:_base];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,([_mode isEqual:@"preflight"]?25LL:320LL)*NSEC_PER_SEC),
                   dispatch_get_main_queue(),^{ if (!self.ended) [self stop:15]; });
}
@end

int muyu_web_trial(const char *arg) {
    @autoreleasepool {
        if (!arg || getuid()==0 || geteuid()!=getuid()) return 2;
        NSString *mode=[NSString stringWithUTF8String:arg];
        if (!mode || ![@[@"preflight",@"overall",@"cpu_single",@"cpu_multi",@"memory",@"gpu",@"extreme"]
                       containsObject:mode]) return 2;
        NSString *text=page(mode);
        if (!text) { fprintf(stderr,"Missing or mismatched v2.8 engine files\n");return 3; }
        NSApplication *app=[NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        LocalEngine *runner=[LocalEngine new];
        runner.result=4;runner.pageText=text;runner.mode=mode;
        app.delegate=runner;
        [app run];
        return runner.result;
    }
}
#ifdef MUYU_WEB_STANDALONE
int main(int argc, char **argv) { return argc==2?muyu_web_trial(argv[1]):2; }
#endif
