// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#include "PianoVideoVTContract.h"
#include "PianoVideoHevcRandomAccess.h"
#include "PianoVideoVTSurface.h"
#include "../VideoDirectAttributes.h"
#include "../VideoDirect.h"
#include "../VideoHw.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
using namespace pianovideo;
static int failures;
#define CHECK(x) do { if(!(x)){std::printf("FAIL line %d: %s\n",__LINE__,#x); ++failures;} } while(0)
// Our synthesized headers isolate each admission boundary; actual Apple wire
// serialization and every compressed packet are also checked by video-v6 --self-test.
struct BitWriter {
  std::vector<uint8_t> raw; unsigned bit = 0;
  void put(uint32_t value, unsigned n) {
    for (unsigned i = n; i; --i) { if (!bit) raw.push_back(0); raw.back() |= ((value >> (i - 1)) & 1) << (7 - bit); bit = (bit + 1) % 8; }
  }
  void ue(uint32_t n) { ++n; unsigned bits = 0; for (auto v = n; v; v >>= 1) ++bits; put(0,bits-1); put(n,bits); }
  void se(int n) { ue(n <= 0 ? uint32_t(-2*n) : uint32_t(2*n-1)); }
  std::vector<uint8_t> nal(uint8_t header) {
    put(1,1); while (bit) put(0,1);
    std::vector<uint8_t> out{header}; unsigned zeros = 0;
    for (auto b:raw) { if (zeros >= 2 && b <= 3) { out.push_back(3); zeros=0; } out.push_back(b); zeros=b?0:zeros+1; }
    return out;
  }
};
static std::vector<uint8_t> makeSps(unsigned profile=77,unsigned poc=0,unsigned refs=2,unsigned width=19,bool fields=false,bool crop=false,unsigned reorder=1) {
  BitWriter b; b.put(profile,8);b.put(profile==66?0xc0:0x40,8);b.put(13,8);b.ue(0);b.ue(0);b.ue(poc);if(!poc)b.ue(1);
  b.ue(refs);b.put(0,1);b.ue(width);b.ue(14);b.put(!fields,1);b.put(1,1);b.put(crop,1);
  b.put(1,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);
  b.put(1,1);b.put(1,1);b.ue(0);b.ue(0);b.ue(9);b.ue(9);b.ue(reorder);b.ue(refs);
  return b.nal(0x67);
}
static std::vector<uint8_t> makePps(bool entropy=true,unsigned groups=0,bool redundant=false,unsigned sps=0) {
  BitWriter b;b.ue(0);b.ue(sps);b.put(entropy,1);b.put(0,1);b.ue(groups);b.ue(1);b.ue(0);b.put(1,1);b.put(2,2);
  b.se(-2);b.se(0);b.se(-2);b.put(1,1);b.put(0,1);b.put(redundant,1);return b.nal(0x68);
}
static std::vector<uint8_t> avcc(const std::vector<uint8_t> &s,const std::vector<uint8_t> &p) {
  std::vector<uint8_t> out{1,s[1],s[2],s[3],0xff,0xe1,uint8_t(s.size()>>8),uint8_t(s.size())};
  out.insert(out.end(),s.begin(),s.end());out.push_back(1);out.push_back(uint8_t(p.size()>>8));out.push_back(uint8_t(p.size()));out.insert(out.end(),p.begin(),p.end());return out;
}
static std::vector<uint8_t> picture(const avc::Config &c,unsigned type,unsigned frame,unsigned poc,unsigned firstMb=0,bool idr=false,bool reference=true,unsigned pps=0) {
  BitWriter b;b.ue(firstMb);b.ue(type);b.ue(pps);b.put(frame,c.s.frameBits);if(idr)b.ue(0);if(!c.s.pocType)b.put(poc,c.s.pocBits);
  return b.nal(uint8_t((reference?0x60:0)|(idr?5:1)));
}
static void appendNal(std::vector<uint8_t> &out,const std::vector<uint8_t> &nal) {
  const auto at=out.size();out.resize(at+4);vtwire::put32(out.data()+at,uint32_t(nal.size()));out.insert(out.end(),nal.begin(),nal.end());
}
static void appendAtom(std::vector<uint8_t> &out,uint32_t kind,const void *p,uint32_t n) {
  const auto at=out.size();out.resize(at+8+n);vtwire::put32(out.data()+at,8+n);vtwire::put32(out.data()+at+4,kind);if(n)memcpy(out.data()+at+8,p,n);
}
static std::vector<uint8_t> frameRequest(const std::vector<uint8_t> &sample,uint32_t flags=1,unsigned count=1,unsigned sizeDelta=0,unsigned timingBytes=72,bool withSsiz=true,bool withStia=true,bool withFop=false) {
  using namespace vtwire;
  uint8_t uuid[16]={},head[256]={};Writer w(head,sizeof head);w.header(cc("dfrm"),FlagRequest,uuid,23);w.s64(cc(",frm"),124);w.u32(cc(",dfl"),flags);
  if(withFop) w.u32(cc(",fop"),0);
  std::vector<uint8_t> body;uint32_t bytes=uint32_t(sample.size())+sizeDelta;uint8_t timing[80]={};
  uint32_t scale=90000,valid=1;memcpy(timing+24+8,&scale,4);memcpy(timing+24+12,&valid,4);
  appendAtom(body,cc("nsmp"),&count,4);
  if(withSsiz) appendAtom(body,cc("ssiz"),&bytes,4);
  if(withStia) appendAtom(body,cc("stia"),timing,timingBytes);
  appendAtom(body,cc("sdat"),sample.data(),uint32_t(sample.size()));
  std::vector<uint8_t> sbuf;appendAtom(sbuf,cc("sbuf"),body.data(),uint32_t(body.size()));
  std::vector<uint8_t> request(head,head+w.size());const auto at=request.size();request.resize(at+16+sbuf.size());
  put32(request.data()+at,uint32_t(16+sbuf.size()));put32(request.data()+at+4,cc("para"));put32(request.data()+at+8,cc(",sbf"));put32(request.data()+at+12,cc("=sbf"));memcpy(request.data()+at+16,sbuf.data(),sbuf.size());return request;
}
static std::vector<uint8_t> entry(unsigned key,uint32_t type,const std::vector<uint8_t> &value) {
  std::vector<uint8_t> body;uint8_t idx[2]={uint8_t(key),uint8_t(key>>8)};
  appendAtom(body,vtwire::cc("idxk"),idx,2);appendAtom(body,type,value.data(),uint32_t(value.size()));
  std::vector<uint8_t> out;appendAtom(out,vtwire::cc("keyv"),body.data(),uint32_t(body.size()));return out;
}
static std::vector<uint8_t> sampleFormatBodyCodec(const std::vector<uint8_t> &conf,uint32_t fourcc,uint32_t width,uint32_t height,uint16_t extKey=105,bool protection=false,bool duplicate=false) {
  using namespace vtwire;uint8_t plist[1024];Plist pl;int top=pl.data(conf.data(),uint32_t(conf.size()));unsigned n=pl.write(top,plist,sizeof plist);
  auto e=entry(extKey,cc("datv"),{plist,plist+n});auto descriptions=e;if(duplicate)descriptions.insert(descriptions.end(),e.begin(),e.end());
  if(protection){auto sinf=entry(109,cc("datv"),{plist,plist+n});descriptions.insert(descriptions.end(),sinf.begin(),sinf.end());}
  auto dict=entry(49,cc("dict"),descriptions);std::vector<uint8_t> extn;appendAtom(extn,cc("dict"),dict.data(),uint32_t(dict.size()));
  std::vector<uint8_t> fdsc;uint32_t media=cc("vide"),codec=fourcc,dims[2]={width,height};
  appendAtom(fdsc,cc("mdia"),&media,4);appendAtom(fdsc,cc("codc"),&codec,4);appendAtom(fdsc,cc("vdim"),dims,8);appendAtom(fdsc,cc("extn"),extn.data(),uint32_t(extn.size()));return fdsc;
}
static std::vector<uint8_t> sampleFormatBody(const std::vector<uint8_t> &conf,bool protection=false,bool duplicate=false) {
  return sampleFormatBodyCodec(conf,vtwire::cc("avc1"),320,240,105,protection,duplicate);
}
static void streamTests() {
  const auto s=makeSps(), p=makePps();auto conf=avcc(s,p);avc::Config c;
  CHECK(avc::config(conf.data(),uint32_t(conf.size()),c));CHECK(c.valid()&&c.pocType==0&&c.hfiProfile()==2&&c.hfiLevel()==4&&c.s.maxReorder==1&&c.s.maxDpb==2);
  auto formatBody=sampleFormatBody(conf);vtwire::Atom fdsc;fdsc.type=vtwire::cc("fdsc");fdsc.body=formatBody.data();fdsc.size=uint32_t(formatBody.size());
  CHECK(vtcontract::sampleFormat(fdsc,c));
  for(auto bad:{sampleFormatBody(conf,true),sampleFormatBody(conf,false,true),sampleFormatBody(avcc(makeSps(77,2),p))}){
    fdsc.body=bad.data();fdsc.size=uint32_t(bad.size());CHECK(!vtcontract::sampleFormat(fdsc,c));
  }
  auto invalidFormat=formatBody;invalidFormat[8]^=1;fdsc.body=invalidFormat.data();fdsc.size=uint32_t(invalidFormat.size());CHECK(!vtcontract::sampleFormat(fdsc,c));
  fdsc.body=formatBody.data();for(unsigned n=0;n<formatBody.size();++n){fdsc.size=n;CHECK(!vtcontract::sampleFormat(fdsc,c));}
  CHECK(c.same(c));avc::Config different=c;different.pps[2]^=1;CHECK(!c.same(different));
  CHECK(!avc::config(nullptr,0,different));
  for(auto invalid:{makeSps(110),makeSps(77,3),makeSps(77,0,17),makeSps(77,0,2,480),makeSps(77,0,2,19,true)}){
    auto bad=avcc(invalid,p);CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));
  }
  {
    auto w336=avcc(makeSps(77,0,2,20),p); avc::Config c336;
    CHECK(avc::config(w336.data(),uint32_t(w336.size()),c336)&&c336.s.width==336&&c336.s.height==240);
  }
  // Streamlined e91190e2 policy: PPS internal fields and avcC profile/level header bytes go to firmware as-is.
  for(auto ppsVar:{makePps(true,1),makePps(true,0,true),makePps(true,0,false,1)}){
    auto ok=avcc(s,ppsVar);CHECK(avc::config(ok.data(),uint32_t(ok.size()),different));
  }
  for(unsigned i:{0u,4u,5u}){auto bad=conf;bad[i]^=1;CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));}
  for(unsigned n=0;n<conf.size();++n)CHECK(!avc::config(conf.data(),n,different));
  std::vector<uint8_t> samples[4];
  appendNal(samples[0],{0x09,0x10});appendNal(samples[0],{0x06,0x80});appendNal(samples[0],picture(c,2,0,0,0,true));
  appendNal(samples[1],picture(c,0,1,6));appendNal(samples[2],picture(c,1,2,2,0,false,false));appendNal(samples[3],picture(c,1,2,4,0,false,false));
  for(auto &sample:samples){
    avc::Picture pic;CHECK(avc::accessUnit(sample.data(),uint32_t(sample.size()),c,&pic));
    std::vector<uint8_t> normalized(sample.size()+c.parameterBytes());
    auto bytes=vtcontract::normalize(sample.data(),uint32_t(sample.size()),normalized.data(),uint32_t(normalized.size()),c,true);
    CHECK(bytes==normalized.size()&&avc::normalized(normalized.data(),bytes,c));
    CHECK(!vtcontract::normalize(sample.data(),uint32_t(sample.size()),normalized.data(),bytes-1,c,true));
    normalized[4]|=0x80;CHECK(!avc::normalized(normalized.data(),bytes,c));normalized[4]&=0x7f;
    vtcontract::InputReport report;
    for(unsigned flags:{0u,1u,2u,3u,5u,8u,9u,11u,15u,17u,0x80000001u}) {auto request=frameRequest(sample,flags);CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&c)&&report.flags==flags&&report.hasToken&&report.token==124&&report.sizesPresent&&report.timingPresent&&!report.hasFop);}
    {auto request=frameRequest(sample,0u,1,0,72,false,false,true);CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&c)&&report.flags==0u&&report.hasFop&&!report.sizesPresent&&!report.timingPresent);}
    CHECK(vtcontract::completionInfo(1u,true,0)==1u&&vtcontract::completionInfo(1u,false,0)==3u&&vtcontract::completionInfo(0u,true,0)==0u&&vtcontract::completionInfo(0u,false,0)==2u&&vtcontract::completionInfo(0u,true,-12909)==2u);
    {vtcontract::DroppedFrames dq;vtcontract::DroppedFrame df;CHECK(dq.push(77,9001,true)&&dq.pop(df)&&df.token==77&&df.syncRequest==9001&&df.sync);}
    for(auto request:{frameRequest(sample,1,2),frameRequest(sample,1,1,1),frameRequest(sample,1,1,0,71),frameRequest(sample,1,1,0,80)})CHECK(!vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&c)&&!report.transportReject);
    for(unsigned i=0;i<sample.size();++i)CHECK(!avc::accessUnit(sample.data(),i,c));
  }
  // Streamlined e91190e2 NAL reader: multi-slice and inline metadata are passed to firmware; missing slice, forbidden bit, bad lengths rejected.
  auto multiple=samples[1];appendNal(multiple,picture(c,0,1,6,120));CHECK(avc::accessUnit(multiple.data(),uint32_t(multiple.size()),c));
  auto empty=std::vector<uint8_t>{};appendNal(empty,s);appendNal(empty,p);CHECK(!avc::accessUnit(empty.data(),uint32_t(empty.size()),c));
  auto protectedHeader=samples[1];protectedHeader[4]|=0x80;CHECK(!avc::accessUnit(protectedHeader.data(),uint32_t(protectedHeader.size()),c));
  auto badLength=samples[1];vtwire::put32(badLength.data(),uint32_t(badLength.size()));CHECK(!avc::accessUnit(badLength.data(),uint32_t(badLength.size()),c));
  // Every bit of the admitted parameter record is bounded even on malformed
  // input; sanitizer runs exercise this same parser used by the kernel.
  for(unsigned i=0;i<conf.size()*8;++i){auto mutated=conf;mutated[i/8]^=uint8_t(1u<<(i%8));avc::Config parsed;(void)avc::config(mutated.data(),uint32_t(mutated.size()),parsed);}
  uint8_t forbidden[]={0x61,0,0,1};CHECK(!avc::ebsp(forbidden,sizeof forbidden));forbidden[3]=3;CHECK(!avc::ebsp(forbidden,sizeof forbidden));
  uint8_t escaped[]={0x61,0,0,3,2};CHECK(avc::ebsp(escaped,sizeof escaped));escaped[4]=4;CHECK(!avc::ebsp(escaped,sizeof escaped));
}
static void multiCodecTests();
static void fragmentAssemblerTests();
static void z67hContractTests();
int main() {
  streamTests();
  fragmentAssemblerTests();
  z67hContractTests();
  uint8_t sample[252], au[287];
  vtwire::put32(sample,248); memcpy(sample+4,session::kAccessUnit+38,248);
  CHECK(vtcontract::sample(sample,sizeof sample));
  CHECK(vtcontract::normalize(sample,sizeof sample,au,sizeof au)==287);
  CHECK(vtcontract::normalizedAu(au,sizeof au));
  CHECK(!vtcontract::sample(sample,251));
  sample[4]=0x61; CHECK(!vtcontract::sample(sample,252)); sample[4]=0x65;
  au[4]^=1; CHECK(!vtcontract::normalizedAu(au,287)); au[4]^=1;
  au[80]=0; au[81]=0; au[82]=1; CHECK(!vtcontract::normalizedAu(au,287));
  std::vector<uint8_t> huge(vtcontract::kMaxAuBytes+1); CHECK(!vtcontract::normalizedAu(huge.data(),uint32_t(huge.size())));
  native::Layout l; CHECK(vtcontract::layout(l,l.bytes)); l.uvOffset=92160; CHECK(!vtcontract::layout(l,l.bytes));
  CHECK(vtcontract::extent(0,384,240,320,92160)); CHECK(!vtcontract::extent(UINT64_MAX,384,240,320,92160));
  CHECK(!vtcontract::extent(0,UINT64_MAX,240,320,92160));
  vtcontract::Surface s; s.base=0x1000;s.size=115200;s.id=1;s.format=vtwire::cc("420v");s.planes=2;
  s.plane[0]={320,240,0,320,0};s.plane[1]={160,120,76800,320,0}; CHECK(vtcontract::surface(s));
  const auto allocation=s.size;s.size=uint64_t(vtcontract::kMaxSurfaceBytes)+1;CHECK(!vtcontract::surface(s));s.size=allocation;
  s.plane[1].nonlinear=1;CHECK(!vtcontract::surface(s));s.plane[1].nonlinear=0;
  s.plane[1].offset=76801;CHECK(!vtcontract::surface(s));
  uint8_t locked[0xc68]={};
  auto put64=[&](unsigned at,uint64_t x){memcpy(locked+at,&x,8);};
  auto put32=[&](unsigned at,uint32_t x){memcpy(locked+at,&x,4);};
  put64(0,0x1000);put32(0x18,27);put64(0x20,115200);put32(0x48,vtwire::cc("420v"));put32(0x58,2);
  for(unsigned p=0;p<2;++p){unsigned at=0x88+p*0x98;put64(at,p?160:320);put64(at+8,p?120:240);put64(at+0x18,p?76800:0);put64(at+0x20,320);locked[at+0x6d]=0xa5;}
  vtcontract::Surface parsed;CHECK(vtcontract::surfaceResult(locked,sizeof locked,27,parsed));
  CHECK(!vtcontract::surfaceResult(locked,sizeof locked-1,27,parsed));CHECK(!vtcontract::surfaceResult(locked,sizeof locked,28,parsed));
  locked[0x88+0x6c]=1;CHECK(!vtcontract::surfaceResult(locked,sizeof locked,27,parsed));locked[0x88+0x6c]=0;
  vtcontract::State st; CHECK(!st.accept());st.started=true;CHECK(st.accept());CHECK(!st.accept());CHECK(st.success());
  st.cancel();CHECK(!st.success());CHECK(st.complete());CHECK(!st.complete());CHECK(!st.accept());
  vtcontract::State finished;finished.started=true;finished.finish();CHECK(!finished.terminal&&finished.accept());finished.finish();CHECK(finished.terminal&&!finished.accept());
  uint8_t ext[46]={};vtwire::put32(ext,46);vtwire::put32(ext+4,vtwire::cc("avcC"));
  const uint8_t prefix[]={1,66,0xc0,13,0xff,0xe1,0,22};memcpy(ext+8,prefix,8);memcpy(ext+16,session::kAccessUnit+4,22);
  ext[38]=1;ext[39]=0;ext[40]=5;memcpy(ext+41,session::kAccessUnit+30,5);
  vtwire::ImageDescription d;d.codec=vtwire::cc("avc1");d.width=320;d.height=240;d.extensions=ext;d.extensionsSize=46;
  CHECK(vtcontract::format(d));d.width=321;CHECK(!vtcontract::format(d));d.width=320;ext[8]=2;CHECK(!vtcontract::format(d));
  ext[8]=1;
  // QuickTime's zero-u32 is legal only at an extension boundary and at EOF.
  std::vector<uint8_t> extensions(ext,ext+sizeof ext);extensions.resize(50);
  d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
  vtcontract::FormatReport report;
  CHECK(vtcontract::format(d,&report)&&report.terminalZero&&report.atomBytes==46&&report.avcBytes==38);
  CHECK(!vtcontract::atoms(d.extensions,d.extensionsSize)); // not a global atoms relaxation
  for(unsigned n=1;n<=8;++n){
    extensions.resize(46+n);d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
    CHECK(vtcontract::format(d)==(n==4));
  }
  extensions.resize(50);extensions.back()=1;d.extensions=extensions.data();d.extensionsSize=50;CHECK(!vtcontract::format(d));
  extensions.back()=0;
  // Reject hidden atoms after a terminator, duplicate avcC, protection and HEVC.
  extensions.insert(extensions.end(),ext,ext+46);d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());CHECK(!vtcontract::format(d));
  extensions.assign(ext,ext+46);extensions.insert(extensions.end(),ext,ext+46);extensions.resize(96);
  d.extensions=extensions.data();d.extensionsSize=96;CHECK(!vtcontract::format(d));
  for(auto kind:{vtwire::cc("sinf"),vtwire::cc("hvcC")}){
    extensions.assign(ext,ext+46);extensions.resize(58);vtwire::put32(extensions.data()+46,8);vtwire::put32(extensions.data()+50,kind);
    d.extensions=extensions.data();d.extensionsSize=58;CHECK(!vtcontract::format(d));
  }
  // A valid atom body ending in zero4 is not mistaken for a terminator.
  extensions.assign(ext,ext+46);extensions.resize(62);vtwire::put32(extensions.data()+46,16);vtwire::put32(extensions.data()+50,vtwire::cc("free"));
  d.extensions=extensions.data();d.extensionsSize=62;CHECK(vtcontract::format(d,&report)&&!report.terminalZero&&report.atomBytes==62);
  uint8_t request[256]={},requestUuid[16]={};vtwire::Writer requestHeader(request,sizeof request);
  requestHeader.header(vtwire::cc("dsta"),vtwire::FlagRequest,requestUuid,103);
  auto *p=request+vtwire::HeaderBytes;vtwire::put32(p,16+136);vtwire::put32(p+4,vtwire::cc("para"));
  vtwire::put32(p+8,vtwire::cc(",fds"));vtwire::put32(p+12,vtwire::cc("=fds"));
  auto *fds=p+16;vtwire::put32(fds,136);vtwire::put32(fds+4,vtwire::cc("avc1"));fds[32]=1;fds[33]=64;fds[35]=240;
  memcpy(fds+86,ext,46);const uint32_t requestBytes=vtwire::HeaderBytes+16+136;
  CHECK(vtcontract::formatRequest(request,requestBytes,report)&&report.terminalZero&&!strcmp(report.decision,"accept"));
  vtwire::put32(request+8,vtwire::cc("dcan"));CHECK(vtcontract::formatRequest(request,requestBytes,report));
  fds[33]=65;CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"dimensions"));fds[33]=64;
  vtwire::put32(fds+4,vtwire::cc("mp4v"));CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"codec"));vtwire::put32(fds+4,vtwire::cc("avc1"));
  vtwire::put32(fds,135);CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"declared-size"));vtwire::put32(fds,136);
  vtwire::put32(p+12,vtwire::cc("=dat"));CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"fds-type"));vtwire::put32(p+12,vtwire::cc("=fds"));
  CHECK(!vtcontract::formatRequest(request,requestBytes-1,report));
  uint8_t wire[256]={},uuid[16]={};vtwire::Writer msg(wire,sizeof wire);msg.header(vtwire::cc("dfrm"),vtwire::FlagRequest,uuid,1);msg.s64(vtwire::cc(",frm"),0);
  CHECK(vtcontract::message(wire,msg.size()));msg.s64(vtwire::cc(",frm"),1);CHECK(!vtcontract::message(wire,msg.size()));
  CHECK(!vtcontract::message(wire,msg.size()-1));
  // The decoded PV envelope: ,frm=s64, ,dfl=u32, ,sbf=sbf containing
  // sbuf with sibling timing/format metadata and raw sdat. Never an HFI ring.
  std::vector<uint8_t> frame(1024);vtwire::Writer fh(frame.data(),uint32_t(frame.size()));
  fh.header(vtwire::cc("dfrm"),vtwire::FlagRequest,uuid,109);fh.s64(vtwire::cc(",frm"),0x123456789abcdefLL);fh.u32(vtwire::cc(",dfl"),1);
  auto *fp=frame.data()+fh.size();const uint32_t sampleEnvelope=8+8+24+8+sizeof sample;
  vtwire::put32(fp,16+sampleEnvelope);vtwire::put32(fp+4,vtwire::cc("para"));vtwire::put32(fp+8,vtwire::cc(",sbf"));vtwire::put32(fp+12,vtwire::cc("=sbf"));
  auto *sb=fp+16;vtwire::put32(sb,sampleEnvelope);vtwire::put32(sb+4,vtwire::cc("sbuf"));
  vtwire::put32(sb+8,32);vtwire::put32(sb+12,vtwire::cc("opts"));
  auto *sd=sb+40;vtwire::put32(sd,8+sizeof sample);vtwire::put32(sd+4,vtwire::cc("sdat"));memcpy(sd+8,sample,sizeof sample);
  const uint32_t fn=fh.size()+16+sampleEnvelope;vtcontract::InputReport input;
  CHECK(vtcontract::inputRequest(frame.data(),fn,input)&&input.hasToken&&input.token==0x123456789abcdefLL&&input.bytes==252&&!memcmp(input.data,sample,252));
  vtwire::put32(sd+8,512);CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&input.hasToken&&!strcmp(input.decision,"sample-not-qualified"));vtwire::put32(sd+8,248);
  CHECK(!vtcontract::inputRequest(frame.data(),fn-1,input));
  vtwire::put32(fp+12,vtwire::cc("=dat"));CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&input.hasToken&&!strcmp(input.decision,"sample-parameter"));vtwire::put32(fp+12,vtwire::cc("=sbf"));
  vtwire::put32(sd+4,vtwire::cc("free"));CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&!strcmp(input.decision,"sdat-layout"));vtwire::put32(sd+4,vtwire::cc("sdat"));
  vtwire::put32(frame.data()+vtwire::HeaderBytes+12,vtwire::cc("=u32"));
  CHECK(!vtcontract::inputRequest(frame.data(),fn,input)&&!input.hasToken);vtwire::put32(frame.data()+vtwire::HeaderBytes+12,vtwire::cc("=s64"));
  // Exactly the first tablet request's six bytes, not just a mutated valid AU.
  const uint8_t badSample[]={0,0,2,0,0x65,0x88};
  vtwire::put32(sd,14);memcpy(sd+8,badSample,sizeof badSample);vtwire::put32(sb,54);vtwire::put32(fp,70);
  CHECK(!vtcontract::inputRequest(frame.data(),fh.size()+70,input)&&input.hasToken&&input.bytes==6&&!strcmp(input.decision,"sample-not-qualified"));
  // Reproduce malformed -> Wait(empty finish) -> oversize -> Wait -> valid
  // -> repeat -> terminal drain. Reject completions retain their own tokens
  // and do not consume or overwrite the accepted AU's completion state.
  vtcontract::State life;life.started=true;vtcontract::RejectedFrames rejects;vtcontract::RejectedFrame rejected;
  CHECK(rejects.push(11,-12909));life.finish();CHECK(!life.terminal&&!life.accepted);
  CHECK(rejects.pop(rejected)&&rejected.token==11&&rejected.error==-12909);CHECK(!rejects.pop(rejected));
  CHECK(rejects.push(12,-12909));life.finish();CHECK(!life.terminal&&!life.accepted);
  CHECK(rejects.pop(rejected)&&rejected.token==12);CHECK(life.accept());CHECK(life.success());
  CHECK(!life.accept()&&rejects.push(14,-12903));CHECK(rejects.pop(rejected)&&rejected.token==14);CHECK(life.success());
  CHECK(life.complete()&&!life.complete());life.finish();CHECK(life.terminal&&!life.accept());
  for(unsigned i=0;i<vtcontract::RejectedFrames::Capacity;++i)CHECK(rejects.push(100+i,-12909));
  CHECK(!rejects.push(999,-12909)); // fail transport, never silently discard
  for(unsigned i=0;i<vtcontract::RejectedFrames::Capacity;++i)CHECK(rejects.pop(rejected)&&rejected.token==100+i);
  CHECK(!rejects.pop(rejected)&&!rejects.push(1,0));
  // Wraparound and cancellation settle each outstanding rejection separately.
  CHECK(rejects.push(21,-12909)&&rejects.push(22,-12903));life.cancel();
  CHECK(rejects.pop(rejected)&&rejected.token==21);CHECK(rejects.pop(rejected)&&rejected.token==22);CHECK(!rejects.pop(rejected));
  uint8_t plist[48]={};memcpy(plist,"bplist00",8);plist[8]=0x5f;plist[9]=0x1f;plist[16]=8;
  plist[22]=1;plist[23]=1;vtwire::put64(plist+24,1);vtwire::put64(plist+32,0);vtwire::put64(plist+40,16);
  char name[96];CHECK(!vtwire::plistString(plist,sizeof plist,name,sizeof name));
  multiCodecTests();
  if(failures)return 1;std::puts("PianoVideo V6 contract: AVC Baseline/Main/High, HEVC, AV1, 4K layout and V5 regression PASS");return 0;
}
static void buildHevcSps(uint16_t w,uint16_t h,uint8_t level,std::vector<uint8_t> &out,uint8_t profile=1,uint8_t bitDepth=8){
  BitWriter b;
  b.put(0,4);b.put(0,3);b.put(1,1); // vps_id, max_sub=0, nesting=1
  const uint32_t compatBit=(profile==2)?29u:30u;
  b.put(0,2);b.put(0,1);b.put(profile,5);b.put(1u<<compatBit,32);b.put(0,32);b.put(0,16);b.put(level,8);
  b.ue(0);b.ue(1);b.ue(w);b.ue(h);b.put(0,1);b.ue(bitDepth-8u);b.ue(bitDepth-8u);
  auto n=b.nal(0x42);
  out={uint8_t((33<<1)),0x01};
  out.insert(out.end(),n.begin()+1,n.end());
}
static void buildAv1SeqHdrObu(uint16_t w,uint16_t h,uint8_t level,std::vector<uint8_t> &out){
  BitWriter b;
  b.put(0,3);b.put(0,1);b.put(0,1); // profile=0, still=0, reduced=0
  b.put(0,1);b.put(0,1);b.put(0,5); // timing=0, init_disp=0, ops_minus1=0
  b.put(0,12);b.put(level,5);if(level>7)b.put(0,1);
  b.put(15,4);b.put(15,4);b.put(w-1u,16);b.put(h-1u,16);
  b.put(1,1);while(b.bit)b.put(0,1);
  out={0x0a,uint8_t(b.raw.size())};
  out.insert(out.end(),b.raw.begin(),b.raw.end());
}
static std::vector<uint8_t> makeFdsRequest(uint32_t fourcc,uint16_t w,uint16_t h,uint32_t atomType,const std::vector<uint8_t> &payload){
  using namespace vtwire;
  std::vector<uint8_t> ext;
  appendAtom(ext,atomType,payload.data(),uint32_t(payload.size()));
  const uint32_t fdsLen=86u+uint32_t(ext.size());
  std::vector<uint8_t> fds(fdsLen,0);
  put32(fds.data(),fdsLen);put32(fds.data()+4,fourcc);
  fds[32]=uint8_t(w>>8);fds[33]=uint8_t(w);fds[34]=uint8_t(h>>8);fds[35]=uint8_t(h);
  memcpy(fds.data()+86,ext.data(),ext.size());
  std::vector<uint8_t> req(HeaderBytes+16+fdsLen,0);
  uint8_t uuid[16]={};Writer wr(req.data(),uint32_t(req.size()));
  wr.header(cc("dsta"),FlagRequest,uuid,201);
  auto *p=req.data()+HeaderBytes;
  put32(p,16u+fdsLen);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
  memcpy(p+16,fds.data(),fds.size());
  return req;
}
static void multiCodecTests(){
  using namespace vtwire;
  // 1. AVC High 640x360 crop=8 from VideoFixture.h
  {
    const uint8_t *spsPtr=session::kAvcHigh640x360+4; // 22 bytes before 00 00 00 01 68
    const uint32_t spsLen=22;
    const uint8_t *ppsPtr=session::kAvcHigh640x360+30; // 6 bytes before 00 00 01 65
    const uint32_t ppsLen=6;
    std::vector<uint8_t> avccBuf{1,spsPtr[1],spsPtr[2],spsPtr[3],0xff,0xe1,0,uint8_t(spsLen)};
    avccBuf.insert(avccBuf.end(),spsPtr,spsPtr+spsLen);
    avccBuf.push_back(1);avccBuf.push_back(0);avccBuf.push_back(uint8_t(ppsLen));
    avccBuf.insert(avccBuf.end(),ppsPtr,ppsPtr+ppsLen);
    auto req=makeFdsRequest(cc("avc1"),640,360,cc("avcC"),avccBuf);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req.data(),uint32_t(req.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Avc&&cfg.width==640&&cfg.height==360&&cfg.codedWidth==640&&cfg.codedHeight==368);
    CHECK(cfg.cropBottom==8&&cfg.hfiProfile()==4&&cfg.hfiLevel()==9);
    const uint8_t *idrPtr=session::kAvcHigh640x360+39;
    const uint32_t idrLen=uint32_t(sizeof(session::kAvcHigh640x360)-39);
    std::vector<uint8_t> au(4+idrLen);
    put32(au.data(),idrLen);memcpy(au.data()+4,idrPtr,idrLen);
    auto fReq=frameRequest(au,1);
    vtcontract::InputReport inRep;
    CHECK(vtcontract::inputRequest(fReq.data(),uint32_t(fReq.size()),inRep,&cfg)&&inRep.isKey);
    std::vector<uint8_t> norm(au.size()+256);
    const uint32_t nLen=vtcontract::normalize(inRep.data,inRep.bytes,norm.data(),uint32_t(norm.size()),cfg,true);
    CHECK(nLen==sizeof(session::kAvcHigh640x360)+1&&!memcmp(norm.data(),session::kAvcHigh640x360,36)&&
          norm[36]==0&&norm[37]==0&&norm[38]==0&&norm[39]==1&&!memcmp(norm.data()+40,idrPtr,idrLen)&&cfg.normalized(norm.data(),nLen));
  }
  // 2. HEVC Main 320x240 and 1920x1080
  {
    std::vector<uint8_t> sps1080; buildHevcSps(1920,1080,120,sps1080);
    std::vector<uint8_t> pps{0x44,0x01,0xc1,0x73,0xd1,0x89};
    std::vector<uint8_t> hvcc(23,0);
    hvcc[0]=1;hvcc[1]=1;hvcc[12]=120;hvcc[16]=0xfd;hvcc[17]=0xf8;hvcc[18]=0xf8;hvcc[21]=0x03;hvcc[22]=2;
    auto addArr=[&](uint8_t type,const std::vector<uint8_t> &nal){
      hvcc.push_back(uint8_t(0x80|type));hvcc.push_back(0);hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size()>>8));hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(),nal.begin(),nal.end());
    };
    addArr(33,sps1080);addArr(34,pps);
    auto req=makeFdsRequest(cc("hvc1"),1920,1080,cc("hvcC"),hvcc);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req.data(),uint32_t(req.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Hevc&&cfg.width==1920&&cfg.height==1080&&cfg.hfiLevel()==5);
    // Reject hvcC inside avc1
    auto badReq=makeFdsRequest(cc("avc1"),1920,1080,cc("hvcC"),hvcc);
    CHECK(!vtcontract::formatRequest(badReq.data(),uint32_t(badReq.size()),rep,&cfg));
    // Verify 320x240 HEVC fixture roundtrip (VPS+SPS+PPS + IDR)
    std::vector<uint8_t> sps320; buildHevcSps(320,240,60,sps320);
    std::vector<uint8_t> hvcc320(23,0);
    hvcc320[0]=1;hvcc320[1]=1;hvcc320[12]=60;hvcc320[16]=0xfd;hvcc320[17]=0xf8;hvcc320[18]=0xf8;hvcc320[21]=0x03;hvcc320[22]=2;
    hvcc320.push_back(0x80|33);hvcc320.push_back(0);hvcc320.push_back(1);
    hvcc320.push_back(uint8_t(sps320.size()>>8));hvcc320.push_back(uint8_t(sps320.size()));hvcc320.insert(hvcc320.end(),sps320.begin(),sps320.end());
    hvcc320.push_back(0x80|34);hvcc320.push_back(0);hvcc320.push_back(1);
    hvcc320.push_back(0);hvcc320.push_back(uint8_t(pps.size()));hvcc320.insert(hvcc320.end(),pps.begin(),pps.end());
    auto req320=makeFdsRequest(cc("hev1"),320,240,cc("hvcC"),hvcc320);
    CHECK(vtcontract::formatRequest(req320.data(),uint32_t(req320.size()),rep,&cfg)&&cfg.hfiLevel()==1);
    // Real HEVC IDR length-prefixed AU
    const uint8_t hevcIdr[]={0x26,0x01,0xaf,0x09};
    std::vector<uint8_t> au(4+sizeof(hevcIdr));put32(au.data(),sizeof(hevcIdr));memcpy(au.data()+4,hevcIdr,sizeof(hevcIdr));
    auto fReq=frameRequest(au,1);vtcontract::InputReport inRep;
    CHECK(vtcontract::inputRequest(fReq.data(),uint32_t(fReq.size()),inRep,&cfg)&&inRep.isKey);
    std::vector<uint8_t> norm(256);
    const uint32_t nLen=vtcontract::normalize(inRep.data,inRep.bytes,norm.data(),uint32_t(norm.size()),cfg,true);
    CHECK(nLen>0&&cfg.normalized(norm.data(),nLen));
  }
  // 3. AV1 Main 4K 3840x2160 and dynamic layout/surface validation
  {
    std::vector<uint8_t> seq4k; buildAv1SeqHdrObu(3840,2160,13,seq4k);
    std::vector<uint8_t> av1c{0x81,13,0x0c,0x00};
    av1c.insert(av1c.end(),seq4k.begin(),seq4k.end());
    auto req=makeFdsRequest(cc("av01"),3840,2160,cc("av1C"),av1c);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req.data(),uint32_t(req.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Av1&&cfg.width==3840&&cfg.height==2160&&cfg.hfiLevel()==13);
    native::Layout l4k;
    l4k.width=3840;l4k.height=2160;l4k.stride=session::nv12Stride(3840);l4k.scanlines=session::nv12Scanlines(2160);
    l4k.yOffset=0;l4k.uvOffset=session::nv12UvOffset(3840,2160);l4k.bytes=session::nv12Bytes(3840,2160);
    CHECK(vtcontract::layout(l4k,l4k.bytes,3840,2160));
    vtcontract::Surface s4k; s4k.base=0x10000; s4k.size=3840ull*2160*3/2; s4k.id=5; s4k.format=cc("420v"); s4k.planes=2;
    s4k.plane[0]={3840,2160,0,3840,0}; s4k.plane[1]={1920,1080,3840ull*2160,3840,0};
    CHECK(vtcontract::surface(s4k,3840,2160));
  }
  // 4. AVC Level 6.0 (4K)
  {
    BitWriter bw;
    bw.put(100,8);bw.put(0,8);bw.put(60,8);bw.ue(0);
    bw.ue(1);bw.ue(0);bw.ue(0);bw.put(0,1);bw.put(0,1);
    bw.ue(0);bw.ue(2);bw.ue(2);bw.put(0,1);
    bw.ue(239);bw.ue(134);bw.put(1,1);bw.put(1,1);bw.put(0,1);bw.put(0,1);
    auto spsNal=bw.nal(0x67);
    auto ppsNal=makePps();
    auto avcc4k=avcc(spsNal,ppsNal);
    auto req=makeFdsRequest(cc("avc1"),3840,2160,cc("avcC"),avcc4k);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req.data(),uint32_t(req.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Avc&&cfg.bitDepth==8&&cfg.hfiLevel()==17);
  }
  // 5. HEVC Main 10 (10-bit hvcC + x420 layout/surface)
  {
    std::vector<uint8_t> sps10; buildHevcSps(3840,2160,153,sps10,2,10);
    std::vector<uint8_t> pps{0x44,0x01,0xc1,0x73,0xd1,0x89};
    std::vector<uint8_t> hvcc(23,0);
    hvcc[0]=1;hvcc[1]=2;hvcc[12]=153;hvcc[16]=0xfd;hvcc[17]=0xfa;hvcc[18]=0xfa;hvcc[21]=0x03;hvcc[22]=2;
    auto addArr=[&](uint8_t type,const std::vector<uint8_t> &nal){
      hvcc.push_back(uint8_t(0x80|type));hvcc.push_back(0);hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size()>>8));hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(),nal.begin(),nal.end());
    };
    addArr(33,sps10);addArr(34,pps);
    auto req=makeFdsRequest(cc("hvc1"),3840,2160,cc("hvcC"),hvcc);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req.data(),uint32_t(req.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Hevc&&cfg.bitDepth==10&&cfg.hfiProfile()==2&&cfg.hfiLevel()==8);
    native::Layout lp10;
    lp10.width=3840;lp10.height=2160;lp10.stride=session::p010Stride(3840);lp10.scanlines=session::p010Scanlines(2160);
    lp10.yOffset=0;lp10.uvOffset=session::p010UvOffset(3840,2160);lp10.bytes=session::p010Bytes(3840,2160);
    lp10.format=cc("x420");lp10.bitdepth=10;
    CHECK(vtcontract::layout(lp10,lp10.bytes,3840,2160));
    vtcontract::Surface sp10; sp10.base=0x10000; sp10.size=lp10.bytes; sp10.id=7; sp10.format=cc("x420"); sp10.planes=2;
    sp10.plane[0]={3840,2160,0,lp10.stride,0}; sp10.plane[1]={1920,1080,lp10.uvOffset,lp10.stride,0};
    CHECK(vtcontract::surface(sp10,3840,2160));
    auto fb=sampleFormatBodyCodec(hvcc,cc("hvc1"),3840,2160,106);
    vtwire::Atom fdsc{cc("fdsc"),fb.data(),uint32_t(fb.size())};
    CHECK(vtcontract::sampleFormat(fdsc,cfg));
    auto badProt=sampleFormatBodyCodec(hvcc,cc("hvc1"),3840,2160,106,true);
    fdsc={cc("fdsc"),badProt.data(),uint32_t(badProt.size())};
    CHECK(!vtcontract::sampleFormat(fdsc,cfg));
    auto mutHvcc=hvcc; mutHvcc.back()^=1;
    auto badMut=sampleFormatBodyCodec(mutHvcc,cc("hvc1"),3840,2160,106);
    fdsc={cc("fdsc"),badMut.data(),uint32_t(badMut.size())};
    CHECK(!vtcontract::sampleFormat(fdsc,cfg));
  }
  // 6. AV1 Main 10-bit
  {
    std::vector<uint8_t> seq10; buildAv1SeqHdrObu(1920,1080,9,seq10);
    std::vector<uint8_t> av1c{0x81,9,0x4c,0x00}; // high_bitdepth=1
    av1c.insert(av1c.end(),seq10.begin(),seq10.end());
    auto req=makeFdsRequest(cc("av01"),1920,1080,cc("av1C"),av1c);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req.data(),uint32_t(req.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Av1&&cfg.bitDepth==10&&cfg.hfiProfile()==0);
    auto fb=sampleFormatBodyCodec(av1c,cc("av01"),1920,1080,107);
    vtwire::Atom fdsc{cc("fdsc"),fb.data(),uint32_t(fb.size())};
    CHECK(vtcontract::sampleFormat(fdsc,cfg));
    auto mutAv1c=av1c; mutAv1c[2]^=0x40;
    auto badMut=sampleFormatBodyCodec(mutAv1c,cc("av01"),1920,1080,107);
    fdsc={cc("fdsc"),badMut.data(),uint32_t(badMut.size())};
    CHECK(!vtcontract::sampleFormat(fdsc,cfg));
  }
  // 7. VP9 Profile 0 (8-bit) and Profile 2 (10-bit) + superframe AU check
  {
    std::vector<uint8_t> vpcc8{1,0,0,0, 0,51,0x80,0x00,0x01,0x01,0x01,0x00}; // FullBox v1, prof=0, lvl=51, 8-bit 4:2:0
    auto req8=makeFdsRequest(cc("vp09"),1920,1080,cc("vpcC"),vpcc8);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req8.data(),uint32_t(req8.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Vp9&&cfg.bitDepth==8&&cfg.hfiProfile()==0&&cfg.hfiLevel()==9);
    auto fb8=sampleFormatBodyCodec(vpcc8,cc("vp09"),1920,1080,108);
    vtwire::Atom fdsc8{cc("fdsc"),fb8.data(),uint32_t(fb8.size())};
    CHECK(vtcontract::sampleFormat(fdsc8,cfg));
    auto badVpcc=vpcc8; badVpcc[5]=50;
    auto badMut=sampleFormatBodyCodec(badVpcc,cc("vp09"),1920,1080,108);
    fdsc8={cc("fdsc"),badMut.data(),uint32_t(badMut.size())};
    CHECK(!vtcontract::sampleFormat(fdsc8,cfg));
    const uint8_t vp9Key[4]={0x80,0x00,0x11,0x22}; // marker=2, prof=0, show_existing=0, frame_type=0 (key)
    const uint8_t vp9Inter[4]={0x84,0x00,0x11,0x22}; // marker=2, prof=0, show_existing=0, frame_type=1 (inter)
    CHECK(cfg.accessUnit(vp9Key,sizeof vp9Key));
    std::vector<uint8_t> sf={vp9Key[0],vp9Key[1],vp9Key[2],vp9Key[3],vp9Inter[0],vp9Inter[1], 0xc1, 4, 2, 0xc1};
    bool sfKey=false; CHECK(cfg.accessUnit(sf.data(),uint32_t(sf.size()),&sfKey)&&sfKey);
    std::vector<uint8_t> vpcc10{1,0,0,0, 2,51,0xa0,0x00,0x01,0x01,0x01,0x00}; // prof=2, 10-bit
    auto req10=makeFdsRequest(cc("vp09"),3840,2160,cc("vpcC"),vpcc10);
    CHECK(vtcontract::formatRequest(req10.data(),uint32_t(req10.size()),rep,&cfg));
    CHECK(cfg.kind==session::Codec::Vp9&&cfg.bitDepth==10&&cfg.hfiProfile()==2);
    const uint8_t vp9p2Key[4]={0x90,0x00,0x11,0x22}; // marker=2, prof_low=0, prof_high=1 (prof=2), show_existing=0, key=0
    bool p2Key=false; CHECK(cfg.accessUnit(vp9p2Key,sizeof vp9p2Key,&p2Key)&&p2Key);
  }
  // 8. ae661013: H.264/HEVC parameter sets decide size (container 1920x1088 / 3840x2176 accepted for 1080/2160 SPS);
  //    VP9/AV1 still enforce container vdim match.
  {
    std::vector<uint8_t> sps1080; buildHevcSps(1920,1080,120,sps1080);
    std::vector<uint8_t> pps{0x44,0x01,0xc1,0x73,0xd1,0x89};
    std::vector<uint8_t> hvcc(23,0);
    hvcc[0]=1;hvcc[1]=1;hvcc[12]=120;hvcc[16]=0xfd;hvcc[17]=0xf8;hvcc[18]=0xf8;hvcc[21]=0x03;hvcc[22]=2;
    auto addArr=[&](uint8_t type,const std::vector<uint8_t> &nal){
      hvcc.push_back(uint8_t(0x80|type));hvcc.push_back(0);hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size()>>8));hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(),nal.begin(),nal.end());
    };
    addArr(33,sps1080);addArr(34,pps);
    // Container says 1920x1088, SPS says 1920x1080 -> accepted with parsed height == 1080.
    auto req1088=makeFdsRequest(cc("hvc1"),1920,1088,cc("hvcC"),hvcc);
    vtcontract::FormatReport rep; codec::Config cfg;
    CHECK(vtcontract::formatRequest(req1088.data(),uint32_t(req1088.size()),rep,&cfg));
    CHECK(cfg.width==1920&&cfg.height==1080);
    // Sample fdsc with vdim 1920x1088 is also accepted for HEVC.
    auto fb1088=sampleFormatBodyCodec(hvcc,cc("hvc1"),1920,1088,106);
    vtwire::Atom fdsc{cc("fdsc"),fb1088.data(),uint32_t(fb1088.size())};
    CHECK(vtcontract::sampleFormat(fdsc,cfg));
    // AVC sample fdsc with vdim 320x256 accepted for 320x240 SPS.
    const auto s=makeSps(), p=makePps(); auto conf=avcc(s,p);
    auto avcReq=makeFdsRequest(cc("avc1"),320,256,cc("avcC"),conf);
    codec::Config avcCfg;
    CHECK(vtcontract::formatRequest(avcReq.data(),uint32_t(avcReq.size()),rep,&avcCfg)&&avcCfg.height==240);
    auto avcFb=sampleFormatBodyCodec(conf,cc("avc1"),320,256,105);
    fdsc={cc("fdsc"),avcFb.data(),uint32_t(avcFb.size())};
    CHECK(vtcontract::sampleFormat(fdsc,avcCfg));
    // VP9 sample fdsc with different vdim MUST still be rejected.
    std::vector<uint8_t> vpcc8{1,0,0,0, 0,51,0x80,0x00,0x01,0x01,0x01,0x00};
    auto vp9Req=makeFdsRequest(cc("vp09"),1920,1080,cc("vpcC"),vpcc8);
    codec::Config vp9Cfg;
    CHECK(vtcontract::formatRequest(vp9Req.data(),uint32_t(vp9Req.size()),rep,&vp9Cfg));
    auto vp9BadDim=sampleFormatBodyCodec(vpcc8,cc("vp09"),1920,1088,108);
    fdsc={cc("fdsc"),vp9BadDim.data(),uint32_t(vp9BadDim.size())};
    CHECK(!vtcontract::sampleFormat(fdsc,vp9Cfg));
  }
  // 9. e91190e2: HEVC Main Still Picture (profile 3) for HEIC + spatial video non-base layer filtering.
  {
    std::vector<uint8_t> spsStill; buildHevcSps(512,512,90,spsStill,3,8);
    std::vector<uint8_t> pps{0x44,0x01,0xc1,0x73,0xd1,0x89};
    std::vector<uint8_t> hvcc(23,0);
    hvcc[0]=1;hvcc[1]=3;hvcc[12]=90;hvcc[21]=0x03;hvcc[22]=2;
    auto addArr=[&](uint8_t type,const std::vector<uint8_t> &nal){
      hvcc.push_back(uint8_t(0x80|type));hvcc.push_back(0);hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size()>>8));hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(),nal.begin(),nal.end());
    };
    addArr(33,spsStill);addArr(34,pps);
    hevc::Config hc;
    CHECK(hevc::config(hvcc.data(),uint32_t(hvcc.size()),hc)&&hc.s.profile==3&&hc.s.width==512&&hc.s.height==512);
    // AU containing base-layer IDR (nuh_layer_id=0) + enhancement-layer IDR (nuh_layer_id=1 -> byte1=0x09).
    const std::vector<uint8_t> baseIdr={0x26,0x01,0xaf,0x09};
    const std::vector<uint8_t> enhIdr={0x26,0x09,0xaf,0x09};
    std::vector<uint8_t> au; appendNal(au,baseIdr); appendNal(au,enhIdr);
    hevc::Picture pic;
    CHECK(hevc::accessUnit(au.data(),uint32_t(au.size()),hc,&pic)&&pic.idr);
    std::vector<uint8_t> norm(au.size()+hc.parameterBytes()+32);
    const uint32_t nLen=hevc::normalize(au.data(),uint32_t(au.size()),norm.data(),uint32_t(norm.size()),hc,false);
    // Enhancement layer stripped -> normalized output holds only 4-byte start code + baseIdr.
    CHECK(nLen==4u+baseIdr.size()&&!memcmp(norm.data()+4,baseIdr.data(),baseIdr.size()));
  }
  // 10. 32a9fa3d: Open-GOP ResetDecoderBeforeDecoding (satt key 10) -> CRA rewritten to BLA_W_LP + RASL skipped.
  {
    std::vector<uint8_t> sps1080; buildHevcSps(1920,1080,120,sps1080);
    std::vector<uint8_t> pps{0x44,0x01,0xc1,0x73,0xd1,0x89};
    std::vector<uint8_t> hvcc(23,0);
    hvcc[0]=1;hvcc[1]=1;hvcc[12]=120;hvcc[21]=0x03;hvcc[22]=2;
    auto addArr=[&](uint8_t type,const std::vector<uint8_t> &nal){
      hvcc.push_back(uint8_t(0x80|type));hvcc.push_back(0);hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size()>>8));hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(),nal.begin(),nal.end());
    };
    addArr(33,sps1080);addArr(34,pps);
    codec::Config cfg; cfg.clear(); CHECK(hevc::config(hvcc.data(),uint32_t(hvcc.size()),cfg.hevc)); cfg.syncHevcInPlace();
    const std::vector<uint8_t> craNal={uint8_t(21u<<1),0x01,0x80,0x11};
    std::vector<uint8_t> craAu; appendNal(craAu,craNal);
    for(uint8_t boolByte:{uint8_t(9),uint8_t(8)}){
      std::vector<uint8_t> bplist={'b','p','l','i','s','t','0','0',boolByte,8,0,0,0,0,0,0,1,1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,9};
      auto resetEntry=entry(10,cc("bulv"),bplist);
      std::vector<uint8_t> satt; appendAtom(satt,cc("dict"),resetEntry.data(),uint32_t(resetEntry.size()));
      std::vector<uint8_t> body; uint32_t one=1;
      appendAtom(body,cc("nsmp"),&one,4);
      appendAtom(body,cc("satt"),satt.data(),uint32_t(satt.size()));
      appendAtom(body,cc("sdat"),craAu.data(),uint32_t(craAu.size()));
      std::vector<uint8_t> sbuf; appendAtom(sbuf,cc("sbuf"),body.data(),uint32_t(body.size()));
      uint8_t uuid[16]={}, head[128]={}; Writer hw(head,sizeof head);
      hw.header(cc("dfrm"),FlagRequest,uuid,55); hw.s64(cc(",frm"),77); hw.u32(cc(",dfl"),1);
      std::vector<uint8_t> req(head,head+hw.size()); const auto at=req.size();
      req.resize(at+16+sbuf.size()); put32(req.data()+at,uint32_t(16+sbuf.size())); put32(req.data()+at+4,cc("para"));
      put32(req.data()+at+8,cc(",sbf")); put32(req.data()+at+12,cc("=sbf")); memcpy(req.data()+at+16,sbuf.data(),sbuf.size());
      vtcontract::InputReport r;
      CHECK(vtcontract::inputRequest(req.data(),uint32_t(req.size()),r,&cfg));
      CHECK(r.isHevc&&r.hevcPicture.cra&&r.restart==(boolByte==9));
      std::vector<uint8_t> norm(craAu.size()+cfg.hevc.parameterBytes()+32);
      const uint32_t nLen=vtcontract::normalize(r.data,r.bytes,norm.data(),uint32_t(norm.size()),cfg,true,r.restart);
      hevc::Picture np;
      CHECK(nLen>0&&hevc::normalized(norm.data(),nLen,cfg.hevc,&np));
      if(boolByte==9) CHECK(np.bla&&!np.cra&&np.nalType==hevc::BlaWithLeading);
      else CHECK(np.cra&&!np.bla&&np.nalType==hevc::Cra);
    }
    // RandomAccessState::classify with restart=true forces post-seek RASL drop even after steady playback.
    hevc::RandomAccessState ra;
    hevc::Picture idr{}, trail{}, cra{}, rasl{};
    idr.idr=idr.irap=true; trail.trail=true; cra.cra=cra.irap=true; rasl.rasl=true;
    CHECK(ra.classify(idr,true)==hevc::RaAction::PrependParamsAndDecode);
    CHECK(ra.classify(trail,false)==hevc::RaAction::Decode);
    // Normal CRA mid-stream keeps RASL decodable.
    CHECK(ra.classify(cra,false,false)==hevc::RaAction::PrependParamsAndDecode);
    CHECK(ra.classify(rasl,false)==hevc::RaAction::Decode);
    // Seek CRA (restart=true) switches to HandleCraAsBlaFlag -> drops following RASL.
    CHECK(ra.classify(cra,false,true)==hevc::RaAction::PrependParamsAndDecode);
    CHECK(ra.classify(rasl,false)==hevc::RaAction::DropNoOutput);
    CHECK(ra.classify(trail,false)==hevc::RaAction::Decode);
  }
  // 11. 613ea539: HEIC tile StartTileSession (TDsr >= 1256 B fits in kTileStartBytes=2048, overflows 1024) + dtil + placement.
  {
    const uint8_t uuid[16]={};
    // Prove the 1024-byte buffer that caused -12904 actually fails, while kTileStartBytes (2048) succeeds (>= 1256 B).
    {
      uint8_t smallBuf[1024]; Writer sw(smallBuf,sizeof smallBuf); Plist sp;
      CHECK(!vtcontract::tileStart(sw,uuid,cc("420v"),vtcontract::kMaxCanvasSide,vtcontract::kMaxCanvasSide,sp));
    }
    for(uint32_t fmt:{cc("420v"),cc("xf20")}){
      uint8_t bytes[vtcontract::kTileStartBytes]; Writer tw(bytes,sizeof bytes); Plist tp;
      CHECK(vtcontract::tileStart(tw,uuid,fmt,vtcontract::kMaxCanvasSide,vtcontract::kMaxCanvasSide,tp));
      CHECK(tw.size()>=1256u&&tw.size()<=vtcontract::kTileStartBytes);
      const std::string text(reinterpret_cast<const char *>(bytes),tw.size());
      for(const char *key:{"PixelFormatType","IOSurfaceProperties","TileWidthPixelAlignment","TileHeightPixelAlignment",
                           "TileByteAlignment","MinimumTileWidth","MaximumTileHeight","MinimumDecodableWidth",
                           "DecoderCanClipEdges","MaximumCanvasWidth","MaximumCanvasRowBytes"})
        CHECK(text.find(key)!=std::string::npos);
    }
    // Validate tile placement bounds on a 4096x3072 NV12 canvas.
    vtcontract::Surface canvas;
    canvas.base=0x10000; canvas.size=4096ull*3072*3/2; canvas.id=9; canvas.format=cc("420v"); canvas.planes=2;
    canvas.plane[0]={4096,3072,0,4096,0}; canvas.plane[1]={2048,1536,4096ull*3072,4096,0};
    vtcontract::Placement good{0,0,512,512,512,512};
    CHECK(vtcontract::placement(canvas,cc("420v"),512,512,good));
    vtcontract::Placement oddDx{0,0,512,512,513,512};
    CHECK(!vtcontract::placement(canvas,cc("420v"),512,512,oddDx));
    vtcontract::Placement oob{0,0,512,512,3840,512};
    CHECK(!vtcontract::placement(canvas,cc("420v"),512,512,oob));
    // Validate dtil inputRequest parsing (,til, ,tco, ,tcd, ,opb, ,uui).
    std::vector<uint8_t> spsTile; buildHevcSps(512,512,90,spsTile,3,8);
    std::vector<uint8_t> pps{0x44,0x01,0xc1,0x73,0xd1,0x89};
    std::vector<uint8_t> hvcc(23,0);
    hvcc[0]=1;hvcc[1]=3;hvcc[12]=90;hvcc[21]=0x03;hvcc[22]=2;
    auto addArr=[&](uint8_t type,const std::vector<uint8_t> &nal){
      hvcc.push_back(uint8_t(0x80|type));hvcc.push_back(0);hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size()>>8));hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(),nal.begin(),nal.end());
    };
    addArr(33,spsTile);addArr(34,pps);
    codec::Config tcfg; tcfg.clear(); CHECK(hevc::config(hvcc.data(),uint32_t(hvcc.size()),tcfg.hevc)); tcfg.syncHevcInPlace();
    std::vector<uint8_t> tileAu; appendNal(tileAu,{0x26,0x01,0xaf,0x09});
    std::vector<uint8_t> sbody; uint32_t one=1; appendAtom(sbody,cc("nsmp"),&one,4);
    appendAtom(sbody,cc("sdat"),tileAu.data(),uint32_t(tileAu.size()));
    std::vector<uint8_t> sbuf; appendAtom(sbuf,cc("sbuf"),sbody.data(),uint32_t(sbody.size()));
    uint8_t dtilBuf[512]={}, canvasUuid[16]={1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    uint8_t tco[8]={}, tcd[8]={}, opb[8]={};
    put32(tco,0); put32(tco+4,0); put32(tcd,512); put32(tcd+4,512); put32(opb,512); put32(opb+4,1024);
    Writer dw(dtilBuf,sizeof dtilBuf);
    dw.header(cc("dtil"),FlagRequest,uuid,88);
    dw.s64(cc(",til"),42);
    dw.rawParam(cc(",tco"),cc("=32p"),tco,8);
    dw.rawParam(cc(",tcd"),cc("=32s"),tcd,8);
    dw.rawParam(cc(",opb"),cc("=32p"),opb,8);
    dw.uuid(cc(",uui"),canvasUuid);
    dw.rawParam(cc(",sbf"),cc("=sbf"),sbuf.data(),uint32_t(sbuf.size()));
    CHECK(dw.ok());
    vtcontract::InputReport tr;
    CHECK(vtcontract::inputRequest(dtilBuf,dw.size(),tr,&tcfg,nullptr,true));
    CHECK(tr.token==42&&tr.at.width==512&&tr.at.height==512&&tr.at.dx==512&&tr.at.dy==1024&&!memcmp(tr.canvas,canvasUuid,16));
  }
  // 12. 32-bit unsigned overflow guards in H.264 & HEVC SPS crop and bit-width checks.
  {
    auto putUe32 = [](BitWriter &bw, uint32_t v) {
      const uint64_t code = uint64_t(v) + 1ull;
      unsigned bits = 0;
      for (uint64_t t = code; t; t >>= 1) ++bits;
      bw.put(0, bits - 1u);
      if (bits <= 32u) bw.put(uint32_t(code), bits);
      else { bw.put(uint32_t(code >> 32), bits - 32u); bw.put(uint32_t(code), 32u); }
    };
    // H.264 crop overflow: cropLeft_ue=cropRight_ue=0x40000000 -> (cl+cr)*2 wraps in u32!
    for (uint32_t c0 : {0x40000000u, 0x80000000u}) {
      BitWriter bw;
      bw.put(77,8); bw.put(0x40,8); bw.put(31,8); bw.ue(0);
      bw.ue(0); bw.ue(0); bw.ue(0); // frameM4, pocType=0, pocM4
      bw.ue(2); bw.put(0,1); bw.ue(19); bw.ue(14); bw.put(1,1); bw.put(1,1);
      bw.put(1,1); // frame_cropping_flag=1
      putUe32(bw, c0); putUe32(bw, c0); bw.ue(0); bw.ue(0);
      bw.put(0,1);
      auto badSps = bw.nal(0x67);
      avc::Sps parsed;
      CHECK(!avc::sps(badSps.data(), uint32_t(badSps.size()), parsed));
    }
    // H.264 frameM4 / pocM4 wrap: 0xfffffffc + 4 wraps to 0 in u32!
    for (bool wrapPoc : {false, true}) {
      BitWriter bw;
      bw.put(77,8); bw.put(0x40,8); bw.put(31,8); bw.ue(0);
      if (!wrapPoc) putUe32(bw, 0xfffffffcu); else bw.ue(0);
      bw.ue(0); // pocType=0
      if (wrapPoc) putUe32(bw, 0xfffffffcu); else bw.ue(0);
      bw.ue(2); bw.put(0,1); bw.ue(19); bw.ue(14); bw.put(1,1); bw.put(1,1); bw.put(0,1); bw.put(0,1);
      auto badSps = bw.nal(0x67);
      avc::Sps parsed;
      CHECK(!avc::sps(badSps.data(), uint32_t(badSps.size()), parsed));
    }
    // HEVC crop overflow (0x40000000 / 0x80000000) and bitDepth near-UINT32_MAX wrap.
    for (uint32_t c0 : {0x40000000u, 0x80000000u}) {
      BitWriter bw;
      bw.put(0,4); bw.put(0,3); bw.put(1,1);
      bw.put(0,2); bw.put(0,1); bw.put(1,5); bw.put(1u<<30,32); bw.put(0,32); bw.put(0,16); bw.put(120,8);
      bw.ue(0); bw.ue(1); bw.ue(1920); bw.ue(1080);
      bw.put(1,1); putUe32(bw, c0); putUe32(bw, c0); bw.ue(0); bw.ue(0);
      bw.ue(0); bw.ue(0);
      auto n = bw.nal(0x42);
      std::vector<uint8_t> badSps = {uint8_t(33u<<1), 0x01};
      badSps.insert(badSps.end(), n.begin()+1, n.end());
      hevc::Sps parsed;
      CHECK(!hevc::parseSps(badSps.data(), uint32_t(badSps.size()), parsed));
    }
    for (uint32_t bd : {0xfffffff8u, 0xfffffffau}) {
      BitWriter bw;
      bw.put(0,4); bw.put(0,3); bw.put(1,1);
      bw.put(0,2); bw.put(0,1); bw.put(1,5); bw.put(1u<<30,32); bw.put(0,32); bw.put(0,16); bw.put(120,8);
      bw.ue(0); bw.ue(1); bw.ue(1920); bw.ue(1080);
      bw.put(0,1); putUe32(bw, bd); putUe32(bw, bd);
      auto n = bw.nal(0x42);
      std::vector<uint8_t> badSps = {uint8_t(33u<<1), 0x01};
      badSps.insert(badSps.end(), n.begin()+1, n.end());
      hevc::Sps parsed;
      CHECK(!hevc::parseSps(badSps.data(), uint32_t(badSps.size()), parsed));
    }
  }
}
static void fragmentAssemblerTests() {
  using namespace vtwire;
  int allocs = 0;
  size_t liveBytes = 0;
  auto allocFn = [&](uint32_t sz) -> void * {
    void *p = std::malloc(sz);
    if (p) { ++allocs; liveBytes += sz; }
    return p;
  };
  auto freeFn = [&](void *p, uint32_t sz) {
    if (p) { --allocs; liveBytes -= sz; std::free(p); }
  };
  auto appendRawAtom = [](std::vector<uint8_t> &v, uint32_t key, uint32_t valType,
                          const uint8_t *data, uint32_t len) {
    const uint32_t total = 16u + len;
    const size_t off = v.size();
    v.resize(off + total);
    put32(v.data() + off, total);
    put32(v.data() + off + 4, cc("para"));
    put32(v.data() + off + 8, key);
    put32(v.data() + off + 12, valType);
    if (len) memcpy(v.data() + off + 16, data, len);
  };
  auto makeMsg = [&](uint32_t type, uint32_t flags, const uint8_t uuid[16], uint64_t req) {
    std::vector<uint8_t> v(HeaderBytes, 0);
    put32(v.data(), HeaderBytes);
    put32(v.data() + 4, cc("vtpv"));
    put32(v.data() + 8, type);
    put32(v.data() + 12, flags);
    memcpy(v.data() + 16, uuid, 16);
    put64(v.data() + 32, req);
    return v;
  };
  const uint8_t uuid[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
  const uint8_t uuid2[16] = {9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9};
  // 1. Multi-chunk 2.5 MiB IDR reassembly (meta + 2 FlagFragment slices + final FlagRequest slice).
  const uint32_t part0 = 900u << 10, part1 = 900u << 10, part2 = 760u << 10;
  const uint32_t fullLen = part0 + part1 + part2;
  std::vector<uint8_t> fullSbf(fullLen);
  for (uint32_t i = 0; i < fullLen; ++i) fullSbf[i] = uint8_t((i * 131u + 17u) & 0xffu);
  vtcontract::FragmentAssembler fa;
  uint8_t tokBytes[8]; put64(tokBytes, 42u);
  uint8_t dflBytes[4]; put32(dflBytes, 1u);
  auto c0 = makeMsg(cc("dfrm"), FlagFragment, uuid, 100);
  appendRawAtom(c0, cc(",frm"), cc("=s64"), tokBytes, 8);
  appendRawAtom(c0, cc(",dfl"), cc("=u32"), dflBytes, 4);
  appendRawAtom(c0, cc(",sbf"), cc("=sbf"), fullSbf.data(), part0);
  CHECK(fa.push(c0.data(), uint32_t(c0.size()), false, allocFn, freeFn) == 0 && fa.active());
  auto c1 = makeMsg(cc("dfrm"), FlagFragment, uuid, 101);
  appendRawAtom(c1, cc(",sbf"), cc("=sbf"), fullSbf.data() + part0, part1);
  CHECK(fa.push(c1.data(), uint32_t(c1.size()), false, allocFn, freeFn) == 0 && fa.active());
  auto c2 = makeMsg(cc("dfrm"), FlagRequest, uuid, 102);
  appendRawAtom(c2, cc(",sbf"), cc("=sbf"), fullSbf.data() + part0 + part1, part2);
  CHECK(fa.push(c2.data(), uint32_t(c2.size()), true, allocFn, freeFn) == 0 && fa.active());
  const uint32_t total = fa.totalBytes();
  CHECK(vtcontract::message(fa.buf, total));
  Header h; CHECK(header(fa.buf, total, h) && h.type == cc("dfrm") && h.flags == FlagRequest && h.request == 102);
  int64_t tok = 0; CHECK(paramS64(fa.buf, total, cc(",frm"), tok) && tok == 42);
  Param sbf; CHECK(param(fa.buf, total, cc(",sbf"), sbf) && sbf.type == cc("=sbf") && sbf.size == fullLen);
  CHECK(memcmp(sbf.value, fullSbf.data(), fullLen) == 0);
  fa.reset(freeFn);
  CHECK(!fa.active() && allocs == 0 && liveBytes == 0);

  // 2. Final chunk with empty payload succeeds if previous fragments supplied bytes.
  CHECK(fa.push(c0.data(), uint32_t(c0.size()), false, allocFn, freeFn) == 0);
  auto emptyFinal = makeMsg(cc("dfrm"), FlagRequest, uuid, 103);
  CHECK(fa.push(emptyFinal.data(), uint32_t(emptyFinal.size()), true, allocFn, freeFn) == 0);
  CHECK(fa.sbfLen == part0 && vtcontract::message(fa.buf, fa.totalBytes()));
  fa.reset(freeFn);
  CHECK(allocs == 0 && liveBytes == 0);

  // 3. Reject final-without-start, UUID mismatch, type mismatch, non-=sbf continuation, >16 chunks, >16 MiB.
  CHECK(fa.push(c2.data(), uint32_t(c2.size()), true, allocFn, freeFn) == -12909 && !fa.active());
  CHECK(fa.push(c0.data(), uint32_t(c0.size()), false, allocFn, freeFn) == 0);
  auto badUuid = makeMsg(cc("dfrm"), FlagFragment, uuid2, 104);
  appendRawAtom(badUuid, cc(",sbf"), cc("=sbf"), fullSbf.data(), 16);
  CHECK(fa.push(badUuid.data(), uint32_t(badUuid.size()), false, allocFn, freeFn) == -12909 && !fa.active());
  CHECK(fa.push(c0.data(), uint32_t(c0.size()), false, allocFn, freeFn) == 0);
  auto badType = makeMsg(cc("dtil"), FlagFragment, uuid, 105);
  appendRawAtom(badType, cc(",sbf"), cc("=sbf"), fullSbf.data(), 16);
  CHECK(fa.push(badType.data(), uint32_t(badType.size()), false, allocFn, freeFn) == -12909 && !fa.active());
  CHECK(fa.push(c0.data(), uint32_t(c0.size()), false, allocFn, freeFn) == 0);
  auto badAtom = makeMsg(cc("dfrm"), FlagFragment, uuid, 106);
  appendRawAtom(badAtom, cc(",frm"), cc("=s64"), tokBytes, 8);
  CHECK(fa.push(badAtom.data(), uint32_t(badAtom.size()), false, allocFn, freeFn) == -12909 && !fa.active());
  CHECK(fa.push(c0.data(), uint32_t(c0.size()), false, allocFn, freeFn) == 0);
  for (unsigned k = 1; k < vtcontract::FragmentAssembler::kMaxChunks; ++k) {
    auto s = makeMsg(cc("dfrm"), FlagFragment, uuid, 200 + k);
    appendRawAtom(s, cc(",sbf"), cc("=sbf"), fullSbf.data(), 16);
    CHECK(fa.push(s.data(), uint32_t(s.size()), false, allocFn, freeFn) == 0);
  }
  auto tooMany = makeMsg(cc("dfrm"), FlagRequest, uuid, 300);
  appendRawAtom(tooMany, cc(",sbf"), cc("=sbf"), fullSbf.data(), 16);
  CHECK(fa.push(tooMany.data(), uint32_t(tooMany.size()), true, allocFn, freeFn) == -12909 && !fa.active());
  CHECK(allocs == 0 && liveBytes == 0);
  // Oversized total message (>16 MiB) rejected cleanly.
  std::vector<uint8_t> big(4u << 20, 0xab);
  auto m0 = makeMsg(cc("dfrm"), FlagFragment, uuid, 400);
  appendRawAtom(m0, cc(",frm"), cc("=s64"), tokBytes, 8);
  appendRawAtom(m0, cc(",sbf"), cc("=sbf"), big.data(), uint32_t(big.size()));
  CHECK(fa.push(m0.data(), uint32_t(m0.size()), false, allocFn, freeFn) == 0);
  auto m1 = makeMsg(cc("dfrm"), FlagFragment, uuid, 401);
  appendRawAtom(m1, cc(",sbf"), cc("=sbf"), big.data(), uint32_t(big.size()));
  CHECK(fa.push(m1.data(), uint32_t(m1.size()), false, allocFn, freeFn) == 0);
  CHECK(fa.push(m1.data(), uint32_t(m1.size()), false, allocFn, freeFn) == 0);
  CHECK(fa.push(m1.data(), uint32_t(m1.size()), false, allocFn, freeFn) == -12909 && !fa.active());
  CHECK(allocs == 0 && liveBytes == 0);
}
static void z67hContractTests() {
  using namespace vtwire;
  // 1. Initial & post-reset HEVC CRA -> BLA_W_LP rewrite (shouldRewriteCraAsBla) + RASL dropping.
  {
    hevc::RandomAccessState ra;
    hevc::Picture cra{}, rasl{}, trail{}, idr{};
    cra.cra = cra.irap = true;
    rasl.rasl = true;
    trail.trail = true;
    idr.idr = idr.irap = true;
    // Initial CRA (before entry.open) MUST be rewritten to BLA_W_LP and drop leading RASL.
    CHECK(ra.shouldRewriteCraAsBla(cra, false));
    CHECK(!ra.shouldRewriteCraAsBla(idr, false));
    CHECK(ra.classify(cra, false, false) == hevc::RaAction::PrependParamsAndDecode);
    CHECK(ra.entry.open && ra.entry.begins);
    CHECK(ra.classify(rasl, false) == hevc::RaAction::DropNoOutput);
    CHECK(ra.classify(trail, false) == hevc::RaAction::Decode);
    // Mid-stream CRA (entry.open && !restart) is NOT rewritten; RASL stays decodable.
    CHECK(!ra.shouldRewriteCraAsBla(cra, false));
    CHECK(ra.classify(cra, false, false) == hevc::RaAction::PrependParamsAndDecode);
    CHECK(!ra.entry.begins);
    CHECK(ra.classify(rasl, false) == hevc::RaAction::Decode);
    // Post-reset / seek CRA (entry.open && restart) MUST be rewritten to BLA_W_LP again!
    CHECK(ra.shouldRewriteCraAsBla(cra, true));
    CHECK(ra.classify(cra, false, true) == hevc::RaAction::PrependParamsAndDecode);
    CHECK(ra.entry.begins);
    CHECK(ra.classify(rasl, false) == hevc::RaAction::DropNoOutput);
  }

  // 2. ExtendedPixelsRight + IOSurfaceAllocSize in Dpba + post-PSC Dpba padding change detection.
  {
    const auto a0 = direct::attributesFor(1920u, 1080u, 1920u, 1088u, 8u);
    const auto a1 = direct::attributesFor(1920u, 1080u, 1936u, 1088u, 8u);
    const auto a2 = direct::attributesFor(1920u, 1080u, 1920u, 1120u, 8u);
    CHECK(a1.extendedPixelsRight == 16u && a1.extendedPixelsBottom == 8u);
    CHECK(a1.expectedRawBytes == session::nv12Bytes(1936u, 1088u));
    auto *msg = new PlistMessage<1024>();
    const int top = direct::buildDpbaDict(*msg, a1);
    CHECK(top >= 0);
    const uint32_t n = msg->write(top, msg->bytes, sizeof msg->bytes);
    CHECK(n > 40u && n <= sizeof msg->bytes);
    const std::string text(reinterpret_cast<const char *>(msg->bytes), n);
    CHECK(text.find("ExtendedPixelsRight") != std::string::npos);
    CHECK(text.find("ExtendedPixelsBottom") != std::string::npos);
    CHECK(text.find("IOSurfaceAllocSize") != std::string::npos);
    delete msg;
    // Post-PSC padding change triggers Dpba re-emit; unchanged coded padding does not.
    CHECK(direct::dpbaPaddingChanged(a0.extendedPixelsRight, a0.extendedPixelsBottom, a0.expectedRawBytes, a1));
    CHECK(direct::dpbaPaddingChanged(a0.extendedPixelsRight, a0.extendedPixelsBottom, a0.expectedRawBytes, a2));
    CHECK(!direct::dpbaPaddingChanged(a0.extendedPixelsRight, a0.extendedPixelsBottom, a0.expectedRawBytes, a0));
  }

  // 3. IOSurface::getAllocOffset() validation (vtcontract::validateAllocOffset & direct::checkEligible).
  {
    uint64_t eff = 0;
    CHECK(vtcontract::validateAllocOffset(0u, 115200u, 115200u, eff) && eff == 115200u);
    CHECK(vtcontract::validateAllocOffset(4096u, 115200u, 119296u, eff) && eff == 115200u);
    CHECK(!vtcontract::validateAllocOffset(4096u, 115200u, 115200u, eff));       // allocOffset + allocSize > memLen
    CHECK(!vtcontract::validateAllocOffset(115200u, 115200u, 115200u, eff));     // allocOffset >= memLen
    CHECK(!vtcontract::validateAllocOffset(UINT64_MAX - 16u, 32u, UINT64_MAX, eff)); // u64 overflow

    const auto req = direct::requirementsFor(320u, 240u, 320u, 240u, 0u, 0u, 8u);
    direct::SurfaceDesc sd{};
    sd.id = 7u;
    sd.format = cc("420v");
    sd.planes = 2u;
    sd.allocOffset = 4096u;
    sd.allocSize = req.rawBytes;
    sd.memLen = 4096u + req.rawBytes;
    sd.plane[0] = {320u, 240u, 0u, req.stride, 0u};
    sd.plane[1] = {160u, 120u, req.uvOffset, req.stride, 0u};
    direct::RejectReason reason = direct::RejectReason::None;
    CHECK(direct::checkEligible(req, sd, reason) && reason == direct::RejectReason::None);
    sd.allocOffset = 64u; // unaligned allocOffset + plane0.offset -> OffsetNotAligned4K
    CHECK(!direct::checkEligible(req, sd, reason) && reason == direct::RejectReason::OffsetNotAligned4K);
    sd.allocOffset = 8192u; // pushes plane end past memLen -> SizeTooSmall
    CHECK(!direct::checkEligible(req, sd, reason) && reason == direct::RejectReason::SizeTooSmall);
  }

  // 4. dcap (protocol v6 decoder capabilities) + heap PlistMessage<2048>.
  {
    auto *msg = new PlistMessage<2048>();
    for (uint32_t fcc : {cc("avc1"), cc("hvc1"), cc("av01"), cc("vp09")}) {
      *msg = PlistMessage<2048>{};
      const int top = vtcontract::decoderCapabilities(*msg, fcc, true, true, true);
      CHECK(top >= 0);
      const uint32_t n = msg->write(top, msg->bytes, sizeof msg->bytes);
      CHECK(n > 40u && n <= sizeof msg->bytes);
      const std::string text(reinterpret_cast<const char *>(msg->bytes), n);
      CHECK(text.find("PerProfileSupport") != std::string::npos);
    }
    // Gated off AV1/VP9 returns -1.
    *msg = PlistMessage<2048>{};
    CHECK(vtcontract::decoderCapabilities(*msg, cc("av01"), true, false, false) < 0);
    CHECK(vtcontract::decoderCapabilities(*msg, cc("vp09"), true, false, false) < 0);
    delete msg;
  }

  // 5. AV1 & VP9 showFrame / show_existing_frame parsing.
  {
    auto makeObu = [](uint8_t type, const std::vector<uint8_t> &payload) {
      std::vector<uint8_t> out;
      out.push_back(uint8_t((type << 3) | 0x02u)); // has_size_field=1
      out.push_back(uint8_t(payload.size()));
      out.insert(out.end(), payload.begin(), payload.end());
      return out;
    };
    av1::Config ac{};
    ac.width = 320u; ac.height = 240u; ac.profile = 0u; ac.bitDepth = 8u; ac.reducedStill = false;
    // AV1 frame_hdr (type=3): show_existing_frame=0, frame_type=1 (INTER), show_frame=0 -> hidden!
    auto av1Hidden = makeObu(3u, {0x20u, 0x00u});
    // AV1 frame_hdr (type=3): show_existing_frame=0, frame_type=1 (INTER), show_frame=1 -> shown!
    auto av1Shown = makeObu(3u, {0x30u, 0x00u});
    // AV1 frame_hdr (type=3): show_existing_frame=1 -> shown!
    auto av1ShowExisting = makeObu(3u, {0x80u, 0x00u});
    std::vector<uint8_t> tuCompound = av1Hidden;
    tuCompound.insert(tuCompound.end(), av1Shown.begin(), av1Shown.end());
    av1::Picture ap{};
    CHECK(av1::accessUnit(av1Hidden.data(), uint32_t(av1Hidden.size()), ac, &ap) && !ap.showFrame);
    CHECK(av1::accessUnit(av1Shown.data(), uint32_t(av1Shown.size()), ac, &ap) && ap.showFrame);
    CHECK(av1::accessUnit(av1ShowExisting.data(), uint32_t(av1ShowExisting.size()), ac, &ap) && ap.showFrame);
    CHECK(av1::accessUnit(tuCompound.data(), uint32_t(tuCompound.size()), ac, &ap) && ap.showFrame);

    // VP9 uncompressed header (profile=0): marker=2 (10), profLow=0, profHigh=0, show_existing, frame_type, show_frame.
    vp9::Config vc{};
    vc.profile = 0u; vc.bitDepth = 8u; vc.width = 320u; vc.height = 240u;
    const uint8_t vp9Hidden[4] = {0x84u, 0x00u, 0x00u, 0x00u};      // show_existing=0, inter=1, show_frame=0
    const uint8_t vp9Shown[4]  = {0x86u, 0x00u, 0x00u, 0x00u};      // show_existing=0, inter=1, show_frame=1
    const uint8_t vp9Exist[4]  = {0x88u, 0x00u, 0x00u, 0x00u};      // show_existing=1
    vp9::Picture vp{};
    CHECK(vp9::accessUnit(vp9Hidden, sizeof vp9Hidden, vc, &vp) && !vp.showFrame && !vp.keyframe);
    CHECK(vp9::accessUnit(vp9Shown, sizeof vp9Shown, vc, &vp) && vp.showFrame && !vp.keyframe);
    CHECK(vp9::accessUnit(vp9Exist, sizeof vp9Exist, vc, &vp) && vp.showFrame && vp.showExisting);
  }

  // 6. kSmmuDmaCoherent defaults safely to false (non-coherent until hardware FDT verified) + DeviceLockState failure handling.
  {
    CHECK(kSmmuDmaCoherent == false);
    vtsurface::DeviceLockState dl;
    unsigned unlocks = 0;
    uint32_t lastUnlockOpts = 0xdeadbeefu;
    CHECK(!dl.lock(false, vtsurface::kLockWrite, [&](uint32_t) { return 0; }));
    CHECK(!dl.locked);
    CHECK(!dl.lock(true, vtsurface::kLockWrite, [&](uint32_t) { return -536870212; })); // kIOReturnError
    CHECK(!dl.locked);
    dl.unlock([&](uint32_t o) { ++unlocks; lastUnlockOpts = o; });
    CHECK(unlocks == 0u); // failed lock MUST NOT trigger unmatched unlock!
    CHECK(dl.lock(true, vtsurface::kLockReadOnly, [&](uint32_t o) { return o == vtsurface::kLockReadOnly ? 0 : -1; }));
    CHECK(dl.locked && dl.options == vtsurface::kLockReadOnly);
    dl.unlock([&](uint32_t o) { ++unlocks; lastUnlockOpts = o; });
    CHECK(!dl.locked && unlocks == 1u && lastUnlockOpts == vtsurface::kLockReadOnly);
  }

  // 7. All 13 H.265 Table A.8 HEVC level names + AutoLevel (erhai cc27f7df).
  {
    static constexpr const char *kLevelNames[13] = {
      "1_0", "2_0", "2_1", "3_0", "3_1", "4_0", "4_1", "5_0", "5_1", "5_2", "6_0", "6_1", "6_2"
    };
    static constexpr uint32_t kLevelIdcs[13] = {
      30u, 60u, 63u, 90u, 93u, 120u, 123u, 150u, 153u, 156u, 180u, 183u, 186u
    };
    vtcontract::HevcProfileLevel pl{};
    CHECK(vtcontract::parseHevcProfileLevel("HEVC_Main_AutoLevel", pl));
    CHECK(pl.profile == 1u && pl.levelIdc == 0u && pl.hfiLevel == vtcontract::kHevcAutoLevel);
    CHECK(vtcontract::parseHevcProfileLevel("HEVC_Main10_AutoLevel", pl));
    CHECK(pl.profile == 2u && pl.levelIdc == 0u && pl.hfiLevel == vtcontract::kHevcAutoLevel);
    for (uint32_t i = 0; i < 13u; ++i) {
      char s8[32], s10[32];
      std::snprintf(s8, sizeof s8, "HEVC_Main_%s", kLevelNames[i]);
      std::snprintf(s10, sizeof s10, "HEVC_Main10_%s", kLevelNames[i]);
      CHECK(vtcontract::parseHevcProfileLevel(s8, pl));
      CHECK(pl.profile == 1u && pl.levelIdc == kLevelIdcs[i] && pl.hfiLevel == i);
      CHECK(vtcontract::parseHevcProfileLevel(s10, pl));
      CHECK(pl.profile == 2u && pl.levelIdc == kLevelIdcs[i] && pl.hfiLevel == i);
      CHECK(vtcontract::hevcHfiLevelFromIdc(kLevelIdcs[i]) == i);
      // Must stay consistent with hevc::Config::hfiLevel().
      hevc::Config hc{};
      hc.s.level = kLevelIdcs[i];
      CHECK(hc.hfiLevel() == i);
    }
    for (const char *bad : {
      "HEVC_Main_7_0", "HEVC_Main10_7_0", "HEVC_Main_1_1", "HEVC_Main10_4_2",
      "HEVC_Main12_AutoLevel", "HEVC_Main444_AutoLevel", "HEVC_Main_3_0_extra",
      "H264_High_5_1", "", "HEVC_"
    }) {
      CHECK(!vtcontract::parseHevcProfileLevel(bad, pl));
    }
    CHECK(!vtcontract::parseHevcProfileLevel(nullptr, pl));
    CHECK(vtcontract::hevcHfiLevelFromIdc(0u) == 8u);
  }

  // 8. Non-fatal single-frame deviceLockSurface(0) failure recovery (TransientLockPolicy + CopyOutcome).
  {
    vtsurface::TransientLockPolicy pol;
    CHECK(pol.totalSkips == 0u && pol.consecutiveSkips == 0u &&
          pol.maxConsecutiveSkips == vtsurface::TransientLockPolicy::kDefaultMaxConsecutiveSkips);
    // Transient failure skips single frame cleanly without tearing down session:
    // async dropped frame emits err=0, inf=3 (Async|FrameDropped); sync emits err=0, inf=2.
    vtsurface::DeviceLockState dl;
    unsigned unlockCount = 0;
    CHECK(!dl.lock(true, vtsurface::kLockWrite, [](uint32_t) { return -536870212; }));
    dl.unlock([&](uint32_t) { ++unlockCount; });
    CHECK(unlockCount == 0u);
    CHECK(pol.onLockFailure());
    CHECK(pol.totalSkips == 1u && pol.consecutiveSkips == 1u);
    CHECK(vtcontract::completionInfo(1u, false, 0) == 3u);
    CHECK(vtcontract::completionInfo(0u, false, 0) == 2u);
    // Next frame locks and succeeds -> resets consecutiveSkips, preserves monotonic totalSkips.
    CHECK(dl.lock(true, vtsurface::kLockWrite, [](uint32_t) { return 0; }));
    pol.onSuccess();
    dl.unlock([&](uint32_t) { ++unlockCount; });
    CHECK(unlockCount == 1u && pol.totalSkips == 1u && pol.consecutiveSkips == 0u);
    // Intermittent transient failures across > maxConsecutiveSkips total frames still keep session alive.
    for (unsigned i = 0; i < 20u; ++i) {
      CHECK(pol.onLockFailure());
      pol.onSuccess();
    }
    CHECK(pol.totalSkips == 21u && pol.consecutiveSkips == 0u);
    // Persistent consecutive lock failures beyond cap escalate cleanly to fatal teardown.
    for (unsigned i = 0; i < pol.maxConsecutiveSkips; ++i) CHECK(pol.onLockFailure());
    CHECK(!pol.onLockFailure());
    CHECK(pol.consecutiveSkips == pol.maxConsecutiveSkips + 1u);
    CHECK(vtsurface::CopyOutcome::Ok != vtsurface::CopyOutcome::TransientLockFailed);
    CHECK(vtsurface::CopyOutcome::TransientLockFailed != vtsurface::CopyOutcome::FatalError);
  }

  // 9. Wave z83 P0: HEVC HFI profile enum (Main=0, MainStillPic=1, Main10=2) & big-endian =tim (,pts/,dur) wire parsing.
  {
    hevc::Config hc{};
    hc.s.profile = 1u; hc.s.bitDepth = 8u;  CHECK(hc.hfiProfile() == 0u);
    hc.s.profile = 3u; hc.s.bitDepth = 8u;  CHECK(hc.hfiProfile() == 1u);
    hc.s.profile = 2u; hc.s.bitDepth = 10u; CHECK(hc.hfiProfile() == 2u);
    hc.s.profile = 1u; hc.s.bitDepth = 10u; CHECK(hc.hfiProfile() == 2u);

    // Big-endian =tim parameter decoding for ,pts and ,dur (24-byte CMTime in PV wire format).
    uint8_t buf[256] = {};
    vtwire::Writer w(buf, sizeof buf);
    uint8_t uuid[16] = {1,2,3,4};
    w.header(cc("efrm"), vtwire::FlagRequest, uuid, 77);
    uint8_t ptsRaw[24] = {}, durRaw[24] = {};
    vtwire::put64(ptsRaw, 0x0000000000015f90ull); // 90000
    vtwire::put32(ptsRaw + 8, 90000u);
    vtwire::put32(ptsRaw + 12, 1u);
    vtwire::put64(ptsRaw + 16, 0u);
    vtwire::put64(durRaw, 3000u);
    vtwire::put32(durRaw + 8, 90000u);
    vtwire::put32(durRaw + 12, 1u);
    vtwire::put64(durRaw + 16, 0u);
    w.rawParam(cc(",pts"), cc("=tim"), ptsRaw, 24);
    w.rawParam(cc(",dur"), cc("=tim"), durRaw, 24);
    vtwire::Time pts{}, dur{};
    CHECK(vtwire::paramTime(buf + vtwire::HeaderBytes, w.size() - vtwire::HeaderBytes, cc(",pts"), pts));
    CHECK(vtwire::paramTime(buf + vtwire::HeaderBytes, w.size() - vtwire::HeaderBytes, cc(",dur"), dur));
    CHECK(pts.value == 90000 && pts.timescale == 90000 && pts.flags == 1u && pts.epoch == 0);
    CHECK(dur.value == 3000 && dur.timescale == 90000 && dur.flags == 1u && dur.epoch == 0);
    // Wrong size or type must be rejected.
    uint8_t badBuf[128] = {};
    vtwire::Writer bw(badBuf, sizeof badBuf);
    bw.header(cc("efrm"), vtwire::FlagRequest, uuid, 78);
    bw.rawParam(cc(",pts"), cc("=tim"), ptsRaw, 12);
    CHECK(!vtwire::paramTime(badBuf + vtwire::HeaderBytes, bw.size() - vtwire::HeaderBytes, cc(",pts"), pts));
  }
}
