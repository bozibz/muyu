// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Scripted firmware peer for the real persistent HFI state machine. These are
// ownership/protocol checks, not evidence that any frame decoded on hardware.
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <vector>
#include <array>
#include <memory>
#include <string>
#include <CommonCrypto/CommonDigest.h>
#include "VideoSession.h"
#include "VideoGeometry.h"
using namespace pianovideo;
using namespace pianovideo::session;
static unsigned failures;
#define CHECK(x) do { if (!(x)) {std::printf("FAIL line %u: %s\n",__LINE__,#x);++failures;} } while(0)
struct Hardware {
  uint64_t clock=0;
  std::string log;
  struct Clean { const void *base; uint64_t bytes; };
  bool coherent = true;
  std::vector<Clean> cleans;
  bool dmaCoherent() const { return coherent; }
  void cleanToPoc(const void *p, uint64_t bytes) { cleans.push_back({p, bytes}); }
  void barrier() {}
  void stage(int,const char *) {}
  void sleepMs(unsigned n) {clock+=uint64_t(n)*1000;}
  uint64_t nowUs() const {return clock;}
  void note(const char *fmt,...) {
    char line[1024];va_list ap;va_start(ap,fmt);vsnprintf(line,sizeof line,fmt,ap);va_end(ap);
    log+=line;log+='\n';if(std::getenv("VIDEO_STREAM_ECHO"))std::puts(line);
  }
  void hashActive(const volatile uint8_t *base,uint32_t codedW,uint32_t codedH,uint32_t cropL,uint32_t cropT,uint32_t dispW,uint32_t dispH,char text[65]) {
    CC_SHA256_CTX ctx;CC_SHA256_Init(&ctx);
    activeRows(base,codedW,codedH,cropL,cropT,dispW,dispH,[&](const uint8_t *p,unsigned n){CC_SHA256_Update(&ctx,p,n);});
    uint8_t digest[32];CC_SHA256_Final(digest,&ctx);hexDigest(digest,text);
  }
  void hashActive(const volatile uint8_t *base,char text[65]) {
    hashActive(base,320,240,0,0,320,240,text);
  }
};
struct Registers {
  bool fault=false,watchdog=false;
  uint32_t rd(uint64_t pa) {return pa==kIris+kWrapperIntrStatus?(watchdog?8:0):(fault&&(pa&4095)==vsmmu::kFsr?2:0);}
};
using Words=std::vector<uint32_t>;
struct Peer {
  Hardware hw;Registers ops;vsmmu::Plan plan;hfi::Mem mem;hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords]={},rx[hfi::kBufferWords]={};
  struct {volatile uint8_t *arena=nullptr;} dma;
  struct {uint32_t fsr=0;} rep;
  unsigned watchdogSamples=0,watchdogSeen=0,rxEvents=0;
  std::vector<uint32_t> uc;
  std::vector<uint8_t> arena;
  std::array<Words,stream::Inputs> inputs;
  std::array<bool,stream::Inputs> inputPending={};
  std::array<Words,64> raws;
  std::array<bool,64> rawPending={};
  std::array<Words,stream::ZcSlots> zcWords;
  std::array<bool,stream::ZcSlots> zcPending={};
  std::vector<Words> releasePending;
  std::vector<uint32_t> headers,packets,comvCounts,comvSizes;
  uint32_t sid=0;
  unsigned n=4,etbs=0,ftbs=0,zcFtbs=0,dpbs=0,opens=0,closes=0,stops=0,drains=0;
  unsigned settingsResume=0,drainInputResume=0,drainRawResume=0;
  uint32_t pscPoc=0,pscProfile=2,pscLevel=4;
  uint32_t pscResolution=0x014000f0,pscDepth=0x00080008,pscCoded=1,pscCrop0=0,pscCrop1=0;
  bool omitOptional=false;
  unsigned decodeOrderProperties=0;
  bool autoEbd=true,autoDrainAck=true,autoDrainLast=true,dropStop=false,dropClose=false,lateClose=false;
  bool lastWithPicture=false;
  uint64_t finalToken=0;
  bool pictureBeforeEbd=false;
  Peer():uc(kUcBytes/4),arena(kArenaBytes) {mem.uc=uc.data();dma.arena=arena.data();hfi::initQueues(mem);plan.bank=3;plan.pages=128;}
  static Words packet(uint32_t type,uint32_t flags,uint32_t port,uint32_t payload,const Words &data={}) {
    Words p={uint32_t(32+4*data.size()),type,flags,payload,port,0x1234,0,0};p.insert(p.end(),data.begin(),data.end());return p;
  }
  void reply(const std::vector<Words> &parts,uint32_t session=0) {
    Words b={32,session?session:sid,0xabc,0,0,0,0,uint32_t(parts.size())};
    for(const auto &p:parts)b.insert(b.end(),p.begin(),p.end());b[0]=uint32_t(4*b.size());
    CHECK(hfi::write(mem,hfi::kMsgq,b.data(),b[0],[]{})==0);
  }
  void psc() {
    std::vector<Words> parts={packet(Settings,0,1,0),packet(0x03000103,0,1,1,{pscResolution}),packet(0x03000105,0,1,13,{pscCrop0,pscCrop1}),
      packet(0x0300010f,0,1,1,{pscDepth}),packet(0x03000120,0,1,1,{pscCoded}),packet(0x03000124,0,1,1,{n})};
    if(!omitOptional){parts.push_back(packet(0x03000128,0,1,1,{pscPoc}));parts.push_back(packet(0x03000107,0,1,1,{pscProfile}));
      parts.push_back(packet(0x03000108,0,1,1,{pscLevel}));}
    parts.push_back(packet(0x03000155,0,1,1,{0x14000003}));reply(parts);
  }
  void ebd(unsigned index,bool duplicate=false) {
    CHECK(index<inputs.size()&&!inputs[index].empty());
    if(index>=inputs.size()||inputs[index].empty())return;
    CHECK(inputPending[index]||duplicate);auto b=inputs[index];b[7]=b[8]=b[9]=0;b[10]=0;
    inputPending[index]=false;reply({packet(Buffers,0,1,5,b)});
  }
  unsigned freeRaw() const {for(unsigned i=0;i<n;++i)if(rawPending[i])return i;return 64;}
  void output(uint64_t token,uint32_t picture=2,uint32_t flags=0,unsigned index=64,bool unknown=false,uint32_t info=0) {
    if(index==64)index=freeRaw();
    CHECK(index<raws.size()&&!raws[index].empty());
    if(index>=raws.size()||raws[index].empty())return;
    CHECK(rawPending[index]||unknown);auto b=raws[index];rawPending[index]=false;
    b[7]=kRawBytes;b[8]=uint32_t(token);b[9]=uint32_t(token>>32);b[10]=flags;
    // Distinguish every output's active rows; consumer can prove retained RAW
    // did not change while other slots were pumped and recycled.
    auto *base=arena.data()+b[2]-kArenaBase;
    for(unsigned y=0;y<240;++y)for(unsigned x=0;x<320;++x)base[y*384+x]=uint8_t(token+x+y);
    for(unsigned y=0;y<120;++y)for(unsigned x=0;x<320;++x)base[kUvOffset+y*384+x]=uint8_t((token>>8)+x+y);
    std::vector<Words> packets={packet(Buffers,0,2,5,b),packet(0x03000162,0,2,1,{picture})};
    if(info)packets.push_back(packet(info,2,2,0));
    reply(packets);
  }
  void zcOutput(unsigned slot,uint64_t token,uint32_t picture=0x81u,uint32_t flags=0,uint32_t bytes=kRawBytes) {
    CHECK(slot<stream::ZcSlots&&zcPending[slot]);
    if(slot>=stream::ZcSlots||!zcPending[slot])return;
    auto b=zcWords[slot];zcPending[slot]=false;
    b[7]=bytes;b[8]=bytes?uint32_t(token):0u;b[9]=bytes?uint32_t(token>>32):0u;b[10]=flags;
    std::vector<Words> packets={packet(Buffers,0,2,5,b)};
    if(bytes)packets.push_back(packet(0x03000162,0,2,1,{picture}));
    reply(packets);
  }
  void emptyLast() {
    const unsigned index=freeRaw();CHECK(index<raws.size());if(index>=raws.size())return;
    auto b=raws[index];rawPending[index]=false;b[7]=b[8]=b[9]=0;b[10]=0x10000000;
    reply({packet(Buffers,0,2,5,b)});
  }
  void packetTrace(const char *,unsigned,const uint32_t *,unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes,const char *) {
    CHECK(hfi::write(mem,hfi::kCmdq,tx,bytes,[]{})==0);
    uint32_t data[hfi::kBufferWords],got=0;
    CHECK(hfi::read(mem,hfi::kCmdq,data,sizeof data,&got,[]{})==0);
    CHECK(got==bytes&&data[7]==1);
    const auto *p=data+8;const auto type=p[1],flags=p[2],port=p[4],payload=p[3];
    headers.push_back(data[2]);packets.push_back(p[5]);
    if(type==Open){CHECK(data[1]==0&&flags==3&&payload==1);sid=p[8];++opens;return 0;}
    CHECK(data[1]==sid);
    if(type==Start){CHECK(flags==3&&payload==0&&(port==1||port==2));return 0;}
    if(type==Resume){
      CHECK(flags==3&&payload==1);
      if(p[8]==Settings){CHECK(port==1);++settingsResume;for(auto b:releasePending){b[10]=1;reply({packet(Buffers,0,1,5,b)});}releasePending.clear();}
      else if(p[8]==Drain){if(port==1)++drainInputResume;else if(port==2)++drainRawResume;else CHECK(false);}
      else CHECK(false);
      return 0;
    }
    if(type==Buffers){
      CHECK(payload==5&&p[0]==96);Words b(p+8,p+24);CHECK((b[10]&0x200)&&!b[3]&&!b[4]&&!b[6]);
      if(b[10]&1){CHECK(flags==3);releasePending.push_back(b);return 0;}
      CHECK(flags==1);
      if(b[0]==Bitstream){
        CHECK(b[1]<stream::Inputs&&!inputPending[b[1]]&&b[7]&&b[7]<=(1u<<20));
        inputs[b[1]]=b;inputPending[b[1]]=true;++etbs;
        if(autoEbd)ebd(b[1]);if(etbs==1)psc();
      } else if(b[0]==Raw){
        if(b[1]>=SelfTest<Peer>::kZcIndexBase && b[1]<SelfTest<Peer>::kZcIndexBase+stream::ZcSlots){
          const unsigned z=b[1]-SelfTest<Peer>::kZcIndexBase;
          CHECK(!zcPending[z]&&b[7]==0);
          zcWords[z]=b;zcPending[z]=true;++zcFtbs;
        } else {
          CHECK(b[1]<64&&!rawPending[b[1]]&&b[7]==0);raws[b[1]]=b;rawPending[b[1]]=true;++ftbs;
        }
      }
      else if(b[0]==Dpb){CHECK(b[1]<n);++dpbs;}
      else if(b[0]==Comv)comvSizes.push_back(b[5]);
      return 0;
    }
    if(type==Drain){
      CHECK(flags==7&&port==1&&payload==0);++drains;
      if(autoDrainAck)reply({packet(Drain,1,1,0)});
      if(autoDrainLast){if(lastWithPicture)output(finalToken,4,0x10000000);else emptyLast();}
      return 0;
    }
    if(type==Stop){CHECK(flags==7);++stops;if(!dropStop)reply({packet(Stop,1,port,0)});return 0;}
    if(type==Close){CHECK(flags==7&&port==0);++closes;if(!dropClose){reply({packet(Close,1,0,0)});if(lateClose)reply({packet(0x03000162,0,2,1,{2})});}return 0;}
    if(type==0x03000193)comvCounts.push_back(p[8]);
    if(type==0x0300015b&&port==1){CHECK(p[8]==1&&payload==1&&etbs==0);++decodeOrderProperties;}
    if(type==Subscribe)CHECK(flags==3&&payload==11);
    else CHECK(type>0x03000000&&type<0x03ffffff&&flags==0);
    return 0;
  }
};
struct Fixture {
  Peer peer;Layout layout;SelfTest<Peer> tx;
  uint32_t sid=0x56361234;
  Fixture():tx(peer,layout) {CHECK(layout.init());tx.streaming=true;tx.checkGolden=false;tx.expectedPoc=0;tx.expectedProfile=2;tx.expectedLevel=4;tx.psc.poc=0;tx.psc.profile=2;tx.psc.level=4;}
  void start(uint64_t token=0x100000001ull) {CHECK(tx.nativeInput(sid,kAccessUnit,sizeof kAccessUnit,token));CHECK(tx.transaction()==0);CHECK(tx.r.psc==1&&peer.opens==1&&peer.drains==0&&peer.decodeOrderProperties==1);}
  void pump() {CHECK(tx.pump()==0);}
  void releaseAll() {SelfTest<Peer>::OutputFrame f;while(tx.popOutput(f))CHECK(tx.releaseOutput(f.index,f.token)==0);}
  void drain() {CHECK(tx.beginDrain()==0);pump();CHECK(tx.drainStatus()==1);}
  void close() {CHECK(tx.shutdown()==0);CHECK(peer.stops==2&&peer.closes==1&&tx.r.closed);}
};
static void fallbackRawTests() {
  // Reproduce the 12 GB tablet's 3840x2160 Main10 session. HFI sees a single
  // slice, while the CPU has separate main and three-frame RAW allocations.
  const auto plan = geometry::compute({Codec::Hevc, 3840, 2160, 10, 12, true, 0});
  CHECK(plan.valid && plan.dpbCount == 11 && (plan.peakWiredBytes >> 20) == 427);
  CHECK(plan.arenaSliceBytes == (512u << 20));
  for (bool coherent : {false, true}) {
    Fixture f;
    auto &l = f.layout;
    auto &tx = f.tx;
    auto &peer = f.peer;
    CHECK(l.init(Codec::Hevc, 3840, 2160, plan.dpbCount, 0, 0, true, true, true));
    CHECK(l.setBase(kArenaBase + (32u << 20), plan.arenaSliceBytes));
    const uint32_t initialBytes = l.bytes, initialSlots = l.used;
    CHECK(!l.appendFallbackRaw(4));
    CHECK(l.bytes == initialBytes && l.used == initialSlots && l.rawOmitted && !l.find(Raw, 0));
    const uint32_t fallbackBytes = l.fallbackRawBytes(3);
    CHECK((fallbackBytes >> 20) == 71 && l.appendFallbackRaw(3));
    CHECK(l.fallbackStart == l.s0End && l.mainBytes == l.s0Start && !l.appendFallbackRaw(3));
    std::unique_ptr<uint8_t[]> main(new uint8_t[l.mainBytes]), raw(new uint8_t[fallbackBytes]);
    tx.dmaArena = main.get();
    tx.dmaFallback = raw.get();
    tx.dmaFallbackBytes = fallbackBytes;
    peer.hw.coherent = coherent;
    tx.codec = Codec::Hevc;
    tx.expectedWidth = tx.expectedCodedW = 3840;
    tx.expectedHeight = tx.expectedCodedH = 2160;
    tx.expectedBitDepth = 10;
    peer.pscResolution = (3840u << 16) | 2160u;
    peer.pscDepth = 0x000a000au;
    peer.n = plan.dpbCount;
    CHECK(tx.fallbackToArenaRaw() == 0);
    f.start(1);
    CHECK(peer.ftbs == 3 && peer.dpbs == plan.dpbCount && !peer.zcFtbs);
    CHECK(peer.hw.cleans.size() == (coherent ? 0u : 4u));
    if (!coherent && !peer.hw.cleans.empty())
      CHECK(peer.hw.cleans.front().base == main.get() && peer.hw.cleans.front().bytes == sizeof kAccessUnit);
    const uint32_t frameBytes = p010Bytes(3840, 2160);
    const uint32_t stride = alignUp(frameBytes, 16384) + 16384;
    for (unsigned i = 0; i < 3; ++i) {
      auto *b = l.find(Raw, i);
      CHECK(b && b->queued && peer.raws[i].size() == 16);
      if (!b || peer.raws[i].size() != 16) return;
      uint32_t sub = ~0u;
      CHECK(tx.rawCpu(*b, &sub) == raw.get() + i * stride && sub == i * stride);
      CHECK(peer.raws[i][2] == l.baseIova + initialBytes + i * stride && peer.raws[i][5] == frameBytes);
      if (!coherent && peer.hw.cleans.size() == 4)
        CHECK(peer.hw.cleans[1+i].base == raw.get() + i * stride && peer.hw.cleans[1+i].bytes == frameBytes);
    }
    // Complete and recycle the last slot, then drain and resume with the first.
    auto reply = peer.raws[2];
    reply[7] = frameBytes;
    reply[8] = 1;
    reply[10] = 0;
    peer.rawPending[2] = false;
    peer.reply({Peer::packet(Buffers, 0, 2, 5, reply), Peer::packet(0x03000162, 0, 2, 1, {1})});
    f.pump();
    f.releaseAll();
    CHECK(peer.ftbs == 4 && peer.rawPending[2]);
    if (!coherent && !peer.hw.cleans.empty()) CHECK(peer.hw.cleans.back().base == raw.get() + 2 * stride);
    f.drain();
    peer.hw.cleans.clear();
    CHECK(tx.streamSubmit(kAccessUnit, sizeof kAccessUnit, 2) == 0);
    CHECK(peer.ftbs == 5 && peer.rawPending[0]);
    CHECK(peer.hw.cleans.size() == (coherent ? 0u : 2u));
    if (!coherent && peer.hw.cleans.size() == 2) CHECK(peer.hw.cleans[0].base == raw.get());
    f.pump();
    f.close();
  }
  // No CPU view, or a descriptor shorter than the final frame, must leave
  // direct mode and all firmware queue ownership unchanged.
  for (bool missing : {true, false}) {
    Fixture f;
    auto &l = f.layout;
    CHECK(l.init(Codec::Avc, 320, 240, 4, 0, 0, false, true, true));
    CHECK(l.appendFallbackRaw(2));
    std::vector<uint8_t> raw(l.bytes - l.fallbackStart);
    f.tx.dmaFallback = missing ? nullptr : raw.data();
    f.tx.dmaFallbackBytes = uint32_t(raw.size() - 16385u);
    f.tx.rawStarted = f.tx.zcMode = true;
    f.peer.hw.coherent = false;
    CHECK(f.tx.fallbackToArenaRaw() == kErrHfi && f.tx.zcMode);
    CHECK(!l.find(Raw, 0)->queued && !l.find(Raw, 1)->queued && !f.peer.ftbs && f.peer.hw.cleans.empty());
  }
}
static void ledgerTests() {
  stream::Ledger l;
  l.inputSlots = 2u; // legacy 2-slot fixture mode
  CHECK(l.freeInput()==0&&!l.find(1));
  CHECK(!l.submit(1,0)&&!l.ebd(0)&&!l.picture(1,0)&&!l.release(0,1)&&!l.retire(1));
  for(unsigned i=0;i<stream::Credits;++i)CHECK(l.accept(i+1));
  CHECK(!l.accept(99)&&!l.accept(1)&&l.pending==8&&l.highWater==8&&l.accepted==8);
  CHECK(l.submit(1,0)&&l.submit(2,1));CHECK(l.freeInput()==-1&&!l.submit(3,0)&&!l.submit(3,2));
  CHECK(l.picture(2,1)&&l.picture(1,0));CHECK(!l.picture(1,2)&&!l.picture(3,2));
  CHECK(l.ebd(1)&&!l.ebd(1));CHECK(l.freeInput()==1&&l.submit(3,1));CHECK(l.inputReuse==1);
  CHECK(!l.release(0,2)&&l.release(0,1)&&!l.release(0,1));
  CHECK(l.retire(1)&&!l.retire(1)&&l.pending==7);
  CHECK(l.ebd(0)&&l.ebd(1));
  CHECK(l.beginDrain()&&l.barrier==8&&!l.accept(10));CHECK(l.beginDrain()&&!l.drainReady());
  l.ack=true;CHECK(!l.drainReady());l.last=true;CHECK(l.drainReady()&&!l.drained());
  CHECK(l.release(1,2));for(unsigned i=2;i<=8;++i)CHECK(l.retire(i));
  CHECK(l.drained()&&l.paused&&!l.draining&&!l.drained());CHECK(l.beginDrain()&&l.paused);
  CHECK(l.resume()&&!l.resume()&&!l.ack&&!l.last);
  CHECK(l.accept(11)&&l.submit(11,0)&&l.picture(11,0)&&l.rawReuse==1);l.cancel();
  CHECK(l.stopped&&l.cancelled==1&&!l.pending&&!l.accept(12)&&!l.submit(11,1)&&!l.beginDrain());
  // Cancellation settles identities while physical loans remain owned until
  // the consumer releases them or final quiesce fences the entire arena.
  CHECK(!l.loansEmpty()&&l.release(0,11)&&!l.release(0,11)&&l.loansEmpty());
}
static void guestTests() {
  stream::Guest guest;
  constexpr uint32_t dbuf=0x44627566,demt=0x44656d74;
  CHECK(!guest.matches(100,dbuf)&&!guest.reply(100,dbuf)&&!guest.expired(999999));
  CHECK(!guest.begin(0,dbuf,10)&&!guest.begin(100,0,10)&&guest.begin(100,dbuf,10));
  CHECK(guest.deadline==2010&&guest.matches(100,dbuf)&&!guest.matches(99,dbuf)&&!guest.matches(100,demt));
  CHECK(!guest.begin(101,demt,20)&&!guest.reply(99,dbuf)&&!guest.reply(100,demt));
  CHECK(!guest.expired(2009)&&guest.expired(2010));
  CHECK(!(guest.matches(100,dbuf)&&!guest.expired(2010))); // actual handler rejects overdue replies
  guest.clear();CHECK(!guest.type&&!guest.request&&!guest.expired(9000));
  CHECK(guest.begin(101,dbuf,9000)&&guest.reply(101,dbuf)&&!guest.reply(101,dbuf)&&!guest.matches(101,dbuf));
  CHECK(!guest.expired(999999));
  // The next stage can replace a replied request, while stale/duplicate Dbuf
  // replies cannot settle the Demt acknowledgement for the same frame.
  CHECK(guest.begin(102,demt,9100)&&!guest.reply(101,dbuf)&&!guest.reply(102,dbuf)&&guest.reply(102,demt));
  guest.clear();CHECK(guest.begin(103,dbuf,9200));guest.cancel();
  CHECK(guest.stopped&&!guest.type&&!guest.reply(103,dbuf)&&!guest.begin(104,demt,9300));
  // New native epoch uses a distinct Guest object. Cancelling its predecessor
  // is irreversible, even if a new session starts its request sequence at100.
  stream::Guest replacement;CHECK(replacement.begin(100,dbuf,9300));CHECK(!guest.reply(100,dbuf));
  CHECK(replacement.reply(100,dbuf));replacement.clear();
  // A send failure leaves an owned pending stage until its deadline/cancel;
  // clearing it prematurely would make a late reply match a newer output.
  CHECK(replacement.begin(101,demt,10000)&&!replacement.begin(102,dbuf,10001));
  CHECK(!replacement.expired(11999)&&replacement.expired(12000));replacement.cancel();
  CHECK(!replacement.reply(101,demt)&&!replacement.expired(12001));
}
static void ownerTests() {
  stream::Owner o;uint32_t a=0,b=0;
  CHECK(o.acquire(nullptr)==-22&&o.acquire(&a)==0&&o.owns(a));
  CHECK(o.acquire(&b)==-16&&!o.owns(a+1)&&!o.start(a+1));CHECK(o.start(a)&&!o.start(a));
  CHECK(o.closing(a,true)==-16&&o.closing(a+1,false)==-22&&o.closing(a,false)==0&&!o.owns(a));
  CHECK(o.acquire(&b)==-16);o.closed(false);CHECK(o.phase==stream::Owner::Idle&&o.acquire(&b)==0&&b!=a);
  CHECK(o.closing(b,false)==0);o.closed(true);CHECK(o.phase==stream::Owner::Poisoned&&o.acquire(&a)==-16);
}
static void persistentTests() {
  Fixture f;f.start();f.pump();CHECK(f.tx.r.ebd==1);
  CHECK(f.peer.comvCounts==std::vector<uint32_t>({4,4})&&f.peer.comvSizes==std::vector<uint32_t>({172544,172544}));
  f.peer.autoEbd=false;
  const uint8_t au[]={0,0,0,1,0x41,0x9a,0x22};
  CHECK(f.tx.streamSubmit(au,sizeof au,0x100000002ull)==0);
  CHECK(f.tx.streamSubmit(au,sizeof au,0x100000003ull)==0);
  const auto etbs=f.tx.r.etb;
  CHECK(f.tx.streamSubmit(au,sizeof au,0x100000004ull)==1&&f.tx.r.etb==etbs&&f.tx.ledger.pending==3);
  f.peer.output(0x100000003ull,4);f.peer.output(0x100000002ull,2);f.peer.output(0x100000001ull,1);f.pump();
  CHECK(f.tx.r.decoded==3&&f.tx.outputCount==3&&f.tx.r.ebd==1);
  SelfTest<Peer>::OutputFrame a,b,c;
  CHECK(f.tx.popOutput(a)&&f.tx.popOutput(b)&&f.tx.popOutput(c)&&!f.tx.popOutput(c));
  CHECK(a.token==0x100000003ull&&b.token==0x100000002ull&&c.token==0x100000001ull);
  char before[65],after[65];auto *held=f.layout.find(Raw,a.index);f.peer.hw.hashActive(f.peer.dma.arena+held->off,before);
  CHECK(f.tx.releaseOutput(b.index,b.token)==0&&f.tx.releaseOutput(c.index,c.token)==0);
  // FBD never frees an input slot. Both DMA slots stay read-only to the host
  // until their independent, timestamp-free EBDs are parsed.
  CHECK(f.tx.streamSubmit(au,sizeof au,0x100000004ull)==1);
  f.peer.ebd(1);f.pump();CHECK(f.tx.r.ebd==2&&f.tx.ledger.inputOwned[0]&&!f.tx.ledger.inputOwned[1]);
  CHECK(f.tx.streamSubmit(au,sizeof au,0x100000004ull)==0);f.peer.output(0x100000004ull,2);f.pump();
  CHECK(f.tx.ledger.rawHeld[a.index]&&f.tx.ledger.pending==2);
  f.peer.hw.hashActive(f.peer.dma.arena+held->off,after);CHECK(!std::strcmp(before,after));
  f.releaseAll();CHECK(f.tx.releaseOutput(a.index,a.token)==0);
  f.peer.ebd(0);f.peer.ebd(1);f.pump();CHECK(f.tx.r.ebd==4&&f.tx.r.decoded==4);
  f.drain();CHECK(f.tx.r.drainAck&&f.tx.r.last&&f.peer.drains==1);
  CHECK(f.tx.beginDrain()==0&&f.tx.drainStatus()==1&&f.peer.drains==1);
  CHECK(f.tx.streamSubmit(au,sizeof au,0x100000005ull)==0);
  CHECK(f.peer.drainInputResume==1&&f.peer.drainRawResume==1&&!f.tx.r.last&&!f.tx.r.drainAck);
  f.peer.output(0x100000005ull,2);f.peer.ebd(0);f.pump();f.releaseAll();f.drain();
  CHECK(f.peer.opens==1&&f.peer.dpbs==4&&f.peer.settingsResume==1&&f.tx.r.psc==1);
  CHECK(f.tx.ledger.inputReuse>0&&f.tx.ledger.rawReuse>0&&f.tx.ledger.pending==0&&f.tx.ledger.loansEmpty());
  f.close();CHECK(f.peer.closes==1&&f.peer.drains==2);
  for(unsigned i=0;i<f.peer.headers.size();++i){CHECK(f.peer.headers[i]==i&&f.peer.packets[i]==i);}
}
static void firstPscTests() {
  for(unsigned n:{1u,9u,64u}){
    Fixture f;f.peer.n=n;f.start(77);f.peer.output(77,1);f.pump();f.releaseAll();f.drain();f.close();
    CHECK(f.tx.psc.n==n&&f.peer.dpbs==n&&f.peer.comvCounts==std::vector<uint32_t>({4,n}));
  }
  for(unsigned kind=0;kind<9;++kind){
    Fixture f;
    switch(kind){case 0:f.peer.n=0;break;case 1:f.peer.n=65;break;case 2:f.peer.pscPoc=2;break;
      case 3:f.peer.pscProfile=0;break;case 4:f.peer.pscLevel=5;break;case 5:f.peer.pscResolution=0x01400100;break;
      case 6:f.peer.pscDepth=0x000a000a;break;case 7:f.peer.pscCoded=0;break;case 8:f.peer.pscCrop1=1;break;}
    CHECK(f.tx.nativeInput(f.sid,kAccessUnit,sizeof kAccessUnit,78));CHECK(f.tx.transaction()!=0&&f.tx.r.error);
    CHECK(!f.tx.rawStarted&&f.peer.dpbs==0&&f.peer.ftbs==0&&f.peer.drains==0);
    CHECK(f.tx.shutdown()==0&&f.peer.stops==1&&f.peer.closes==1);
  }
}
static void profileAbiTests() {
  // Pinned gen2/sheng ABI, independent of the AVC header's conversion helper.
  Fixture main;CHECK(main.tx.expectedProfile==2&&main.peer.pscProfile==2);
  main.peer.pscProfile=1;CHECK(main.tx.nativeInput(main.sid,kAccessUnit,sizeof kAccessUnit,98));
  CHECK(main.tx.transaction()!=0&&!main.tx.rawStarted);CHECK(main.tx.shutdown()==0);
  for(unsigned profile:{0u,1u}){
    Fixture baseline;baseline.tx.expectedProfile=0;baseline.tx.expectedPoc=2;
    baseline.tx.psc.profile=0;baseline.tx.psc.poc=2;baseline.peer.pscProfile=profile;baseline.peer.pscPoc=2;
    baseline.start(99);baseline.peer.output(99,1);baseline.pump();baseline.releaseAll();baseline.drain();baseline.close();
  }
}
static void omittedPscTests() {
  Fixture f;f.peer.omitOptional=true;
  f.tx.psc.poc=f.tx.expectedPoc;f.tx.psc.profile=f.tx.expectedProfile;f.tx.psc.level=f.tx.expectedLevel;
  f.start(97);CHECK(!(f.tx.psc.returned&((1u<<6)|(1u<<7)|(1u<<8))));
  CHECK(f.tx.psc.poc==0&&f.tx.psc.profile==2&&f.tx.psc.level==4);
  f.peer.output(97,8);f.pump();f.releaseAll();f.drain();f.close();
}
static void ancillaryPictureTests() {
  // vid-v6a2 RX18: RAW0, 147456 bytes, token4, picture0x81, no error.
  // The pinned gen2 and sheng references test known bits, not a closed enum.
  for(uint32_t picture:{0x81u,0x82u,0x84u,0x88u}){
    Fixture f;f.peer.n=9;f.start(4);f.pump();
    CHECK(f.layout.find(Raw,0)->iova()==0x8252c000);
    f.peer.output(4,picture);const int rc=f.tx.pump();
    CHECK(rc==0&&f.tx.r.error==0&&f.tx.r.decoded==1&&f.tx.outputCount==1);
    if(rc){f.tx.shutdown();continue;}
    SelfTest<Peer>::OutputFrame out;CHECK(f.tx.popOutput(out)&&out.token==4&&out.index==0&&out.bytes==147456);
    CHECK(f.tx.releaseOutput(out.index,out.token)==0&&f.tx.ledger.pending==0);
    f.drain();f.close();
  }
  for(uint32_t picture:{0x80u,0x41u,0x82u}){
    Fixture f;f.start(4);f.pump();
    // Ancillary bits never authorize NOSHOW, a missing AVC kind, or a bad token.
    f.peer.output(picture==0x82?5:4,picture);
    CHECK(f.tx.pump()==kErrHfi&&f.tx.r.decoded==0&&f.tx.outputCount==0);
    f.tx.shutdown();
  }
}
static void finishDispositionTests() {
  using D=stream::FinishDecision;
  // Empty/repeated healthy barriers still run on the worker. An in-flight
  // request may not be replaced by another request ID.
  CHECK(stream::finishDecision(true,false,false,true,false,false)==D::Schedule);
  CHECK(stream::finishDecision(true,false,false,true,false,true)==D::BadState);
  CHECK(stream::finishDecision(true,false,false,true,false,false)==D::Schedule);
  // Exact error lifetime: firstError is saved before stopping, remains during
  // cleanup with an outstanding finish, then survives native/worker close.
  CHECK(stream::finishDecision(true,false,true,true,false,false)==D::Failed);
  CHECK(stream::finishDecision(true,false,true,true,true,true)==D::Failed);
  CHECK(stream::finishDecision(true,false,true,false,true,false)==D::Failed);
  CHECK(stream::finishDecision(true,false,true,false,true,false)==D::Failed);
  // Explicit invalidation has precedence; a failed session is never revived.
  CHECK(stream::finishDecision(true,true,true,false,true,false)==D::BadState);
  CHECK(stream::finishDecision(false,false,true,false,true,false)==D::BadState);
  CHECK(stream::finishDecision(true,false,false,false,true,false)==D::BadState);
}
static void delayedGuestTests() {
  Fixture f;f.start(101);f.peer.output(101,2);f.pump();
  SelfTest<Peer>::OutputFrame held;CHECK(f.tx.popOutput(held));
  stream::Guest guest;CHECK(guest.begin(100,0x44627566,0));
  const uint8_t au[]={0,0,0,1,0x41,0x9a,0x22};
  for(unsigned i=102;i<108;++i){CHECK(f.tx.streamSubmit(au,sizeof au,i)==0);if(i<105)f.peer.output(i,4);f.pump();}
  CHECK(f.tx.r.ebd==7&&f.tx.r.decoded==4&&f.tx.ledger.pending==7&&f.tx.ledger.rawHeld[held.index]);
  // Guest has not replied, but HFI input ownership and output progress continue.
  CHECK(guest.matches(100,0x44627566)&&!guest.expired(1999));
  CHECK(guest.reply(100,0x44627566)&&guest.begin(101,0x44656d74,1999));
  CHECK(f.tx.releaseOutput(held.index,held.token)==0);f.releaseAll();
  CHECK(guest.reply(101,0x44656d74));guest.clear();
  for(unsigned i=105;i<108;++i){f.peer.output(i,4);f.pump();f.releaseAll();}
  CHECK(f.tx.r.decoded==7&&f.tx.ledger.pending==0);f.drain();f.close();
}
static void drainPictureTests() {
  Fixture f;f.start(91);f.peer.lastWithPicture=true;f.peer.finalToken=91;
  CHECK(f.tx.beginDrain()==0);f.pump();CHECK(f.tx.r.decoded==1&&f.tx.r.rawReturns==1&&f.tx.outputCount==1);
  CHECK(f.tx.drainStatus()==2&&!f.tx.ledger.paused);
  SelfTest<Peer>::OutputFrame out;CHECK(f.tx.popOutput(out)&&out.token==91);
  const auto ftbs=f.peer.ftbs;CHECK(f.tx.releaseOutput(out.index,out.token)==0&&f.peer.ftbs==ftbs);
  CHECK(f.tx.drainStatus()==1&&f.tx.ledger.paused&&f.tx.r.last&&f.tx.r.drainAck);f.close();
}
static void noOutputTests() {
  Fixture f;f.start(81);CHECK(f.tx.retireNoOutput(81)==-22);
  CHECK(f.tx.beginDrain()==0);f.pump();CHECK(f.tx.r.decoded==0&&f.tx.outputCount==0&&f.tx.drainStatus()==2);
  CHECK(f.tx.retireNoOutput(999)==-22&&f.tx.retireNoOutput(81)==0&&f.tx.retireNoOutput(81)==-22);
  CHECK(f.tx.drainStatus()==1&&f.tx.ledger.pending==0);f.close();
}
static void capacityTests() {
  Fixture f;f.start(1);f.pump();const uint8_t au[]={0,0,0,1,0x41,0x9a,0x22};
  for(unsigned token=2;token<=8;++token){CHECK(f.tx.streamSubmit(au,sizeof au,token)==0);f.pump();}
  CHECK(f.tx.ledger.pending==8&&f.tx.ledger.highWater==8&&f.tx.streamSubmit(au,sizeof au,9)==1&&f.tx.r.etb==8);
  // Credits count pictures, not EBDs. In streaming Output with an empty input
  // queue (only DPB holds reordered frames while paused/buffering), the 5s VPU
  // watchdog must be suspended so healthy paused sessions are not killed.
  CHECK(f.tx.ledger.inputsEmpty());f.peer.hw.clock+=5000001;CHECK(f.tx.pump()==0&&f.tx.deadline==UINT64_MAX&&!f.tx.r.error);
  CHECK(f.peer.dma.arena==f.peer.arena.data());CHECK(f.tx.shutdown()==0);
}
static void pausedWatchdogResumeAndDrainTests() {
  const uint8_t au[]={0,0,0,1,0x41,0x9a,0x22};
  // 1. Paused >10s with pending DPB frame stays alive; resuming with hung EBD times out after 5s.
  {
    Fixture f;f.start(1);f.pump();
    CHECK(f.tx.ledger.pending==1&&f.tx.ledger.inputsEmpty()&&f.tx.r.stage==Output);
    f.peer.hw.clock+=10000000;CHECK(f.tx.pump()==0&&f.tx.deadline==UINT64_MAX&&!f.tx.r.error);
    f.peer.autoEbd=false;
    CHECK(f.tx.streamSubmit(au,sizeof au,2)==0);
    CHECK(!f.tx.ledger.inputsEmpty()&&f.tx.deadline!=UINT64_MAX);
    f.peer.hw.clock+=4999999;CHECK(f.tx.pump()==0&&!f.tx.r.error);
    f.peer.hw.clock+=2;CHECK(f.tx.pump()==kErrHfiTimeout&&f.tx.r.error==kErrHfiTimeout);
    f.tx.shutdown();
  }
  // 2. Paused >10s then beginDrain() re-arms watchdog and times out after 5s if drain hangs.
  {
    Fixture f;f.start(1);f.pump();
    f.peer.hw.clock+=10000000;CHECK(f.tx.pump()==0&&f.tx.deadline==UINT64_MAX&&!f.tx.r.error);
    f.peer.autoDrainAck=false;f.peer.autoDrainLast=false;
    CHECK(f.tx.beginDrain()==0);
    CHECK(f.tx.ledger.draining&&f.tx.deadline!=UINT64_MAX);
    f.peer.hw.clock+=5000001;CHECK(f.tx.pump()==kErrHfiTimeout&&f.tx.r.error==kErrHfiTimeout);
    f.tx.shutdown();
  }
}
static void zcPrefetchAndErrorMappingTests() {
  // ZC prefetch allowed when (hasChosen || hasInFlight), including finishWanted && hasInFlight && zcQueued == 0.
  CHECK(stream::shouldPrefetchZc(true,0,2,true,false,false,false,false,false));
  CHECK(stream::shouldPrefetchZc(true,1,2,false,true,false,false,false,false));
  CHECK(stream::shouldPrefetchZc(true,0,2,false,true,true,false,false,false));
  CHECK(!stream::shouldPrefetchZc(true,1,2,false,true,true,false,false,false));
  CHECK(!stream::shouldPrefetchZc(true,2,2,true,true,false,false,false,false));
  CHECK(!stream::shouldPrefetchZc(true,0,2,false,false,true,false,false,false));
  CHECK(!stream::shouldPrefetchZc(true,0,2,true,true,false,true,false,false));
  CHECK(!stream::shouldPrefetchZc(true,0,2,true,true,false,false,true,false));
  CHECK(!stream::shouldPrefetchZc(true,0,2,true,true,false,false,false,true));
  CHECK(!stream::shouldPrefetchZc(false,0,2,true,true,false,false,false,false));
  // 11-arg join-only ZC prefetch contract (Z67h): no extra EOS/drain spare prefetch;
  // during finishWanted only fetch if zcQueued == 0 while in-flight frames still need an output slot.
  CHECK(!stream::shouldPrefetchZc(true,1,4,false,true,true,false,false,false,1,false));  // join-only: 1 already queued, no extra drain spare
  CHECK(!stream::shouldPrefetchZc(true,2,4,false,true,true,false,false,false,1,false));  // already >= 1 queued
  CHECK(stream::shouldPrefetchZc(true,0,4,false,true,true,false,false,false,1,false));   // in-flight with 0 queued -> fetch 1
  CHECK(!stream::shouldPrefetchZc(true,0,4,false,false,true,false,false,false,0,true));  // no in-flight & no chosen -> no extra EOS spare
  CHECK(!stream::shouldPrefetchZc(true,1,4,false,false,true,false,false,false,0,true));  // nothing in-flight -> false
  CHECK(!stream::shouldPrefetchZc(true,2,2,false,true,true,false,false,false,3,false));  // clamped to wantPrefetch=2
  CHECK(!stream::shouldPrefetchZc(true,0,4,false,true,true,true,false,false,1,false));   // blocked while current Demt active
  CHECK(!stream::shouldPrefetchZc(true,0,4,false,true,true,false,true,false,1,false));   // blocked while guest request active
  CHECK(!stream::shouldPrefetchZc(true,0,4,false,true,true,false,false,true,1,false));   // blocked while prefetch in flight
  // External VT error mapping: never leak raw -20 or misreport -12903.
  CHECK(stream::externalDecodeError(-20)==stream::kVtDecodeError);
  CHECK(stream::externalDecodeError(-19)==stream::kVtDecodeError);
  CHECK(stream::externalDecodeError(-22)==stream::kVtDecodeError);
  CHECK(stream::externalDecodeError(-16)==stream::kVtDecodeError);
  CHECK(stream::externalDecodeError(0)==stream::kVtDecodeError);
  CHECK(stream::externalDecodeError(-12903)==stream::kVtDecodeError);
  CHECK(stream::externalDecodeError(-12911)==-12911);
  CHECK(stream::externalDecodeError(-12909)==-12909);
  CHECK(stream::externalDecodeError(-12904)==-12904);
  CHECK(stream::externalDecodeError(-12910)==-12910);
  // Sleep encoder bsLoans, wake/ABA, poisoned-encoder, and decoder -16 power-off guards.
  CHECK(!stream::canDestroyEncoderForSleep(true));
  CHECK(!stream::canDestroyEncoderForSleep(false,false,false,0x56360001u,0x56360001u)); // woke during wait
  CHECK(!stream::canDestroyEncoderForSleep(false,true,true,0x56360001u,0x56360001u));   // poisoned
  CHECK(!stream::canDestroyEncoderForSleep(false,true,false,0u,0u));                    // no sid
  CHECK(!stream::canDestroyEncoderForSleep(false,true,false,0x56360001u,0x56360002u));  // ABA sid mismatch
  CHECK(stream::canDestroyEncoderForSleep(false,true,false,0x56360001u,0x56360001u));
  CHECK(!stream::canPowerOffDecoderForSleep(true,false,0u,true));
  CHECK(!stream::canPowerOffDecoderForSleep(false,true,0u,true));
  CHECK(!stream::canPowerOffDecoderForSleep(false,false,1u,true));
  CHECK(!stream::canPowerOffDecoderForSleep(false,false,0u,false));
  CHECK(stream::canPowerOffDecoderForSleep(false,false,0u,true));
}
// Data corrupt (0x06000002) and overflow (0x06000004) spoil only one picture (e.g. open-GOP jump),
// while 0x06000001 remains fatal to the session.
static void corruptPictureTests() {
  for(uint32_t info:{0x06000002u,0x06000004u}) {
    Fixture f;f.start(91);f.peer.output(91,2);f.pump();f.releaseAll();
    const uint8_t au[]={0,0,0,1,0x41,0x9a,0x22};SelfTest<Peer>::OutputFrame out;
    CHECK(f.tx.streamSubmit(au,sizeof au,92)==0&&f.tx.streamSubmit(au,sizeof au,93)==0);f.pump();
    f.peer.output(92,2,0,64,false,info);f.pump();
    CHECK(f.tx.popOutput(out)&&out.token==92&&out.index!=~0u&&out.bytes==0u&&f.tx.releaseOutput(out.index,out.token)==0);
    f.peer.output(93,2);f.pump();
    CHECK(f.tx.popOutput(out)&&out.token==93&&out.bytes==kRawBytes&&f.tx.releaseOutput(out.index,out.token)==0);
    CHECK(!f.tx.r.error&&f.tx.ledger.pending==0);f.drain();f.close();
  }
  Fixture f;f.start(94);f.peer.output(94,2,0,64,false,0x06000001u);CHECK(f.tx.pump()!=0&&f.tx.r.error);f.tx.shutdown();
}
static void negativeTests(unsigned kind) {
  Fixture f;f.start(0x123456789ull);f.pump();
  switch(kind){
    case 0:f.peer.output(999,2);break; // unknown identity
    case 1:f.peer.output(0x123456789ull,2);f.pump();f.peer.output(0x123456789ull,2);break; // duplicate frame on another RAW
    case 2:f.peer.output(0x123456789ull,2,0x10);break; // READONLY must never be recycled
    case 3:f.peer.psc();break; // in-place DRC deliberately unsupported
    case 4:f.peer.reply({Peer::packet(0x03000162,0,2,1,{2})},f.sid+1);break;
    case 5:f.peer.ebd(0,true);break;
    case 6:{auto *b=f.layout.find(Dpb,0);Words v={Dpb,0,b->iova(),0,0,b->size,0,0,0,0,0,0,0,0,0,0};f.peer.reply({Peer::packet(Buffers,0,2,5,v)});break;}
    case 7:f.peer.reply({Peer::packet(0x04000001,4,0,0)});break;
    case 8:f.peer.reply({Peer::packet(0x05000001,8,0,0)});break;
    case 9:f.peer.ops.watchdog=true;break;
    case 10:f.peer.ops.fault=true;break;
    case 11:f.peer.output(0x123456789ull,2,0x20000000);break; // PSC_LAST without supported DRC
    case 12:f.peer.output(0x123456789ull,0);break;
    case 13:f.peer.output(0x123456789ull,0x40);break; // NOSHOW is not a displayable picture
    case 14:{auto *b=f.layout.find(Raw,0);Words v={Raw,0,b->iova()+4096,0,0,b->size,0,kRawBytes,0x23456789,1,0,0,0,0,0,0};f.peer.reply({Peer::packet(Buffers,0,2,5,v),Peer::packet(0x03000162,0,2,1,{2})});break;}
    case 15:f.peer.output(0x123456789ull,2,0x10000000);break; // unsolicited LAST
  }
  CHECK(f.tx.pump()!=0&&f.tx.r.error!=0&&f.peer.dma.arena==f.peer.arena.data());
  f.tx.shutdown();CHECK(f.peer.stops==2&&f.peer.closes==1);
}
static void staleRetiredTests() {
  Fixture f;f.start(73);f.peer.output(73,2);f.pump();SelfTest<Peer>::OutputFrame out;CHECK(f.tx.popOutput(out));
  CHECK(f.tx.releaseOutput(out.index,out.token)==0&&f.tx.ledger.pending==0);
  // A requeued RAW index does not make a late token from its old generation
  // valid; the frame ledger, not RAW FIFO order, controls identity.
  f.peer.output(73,2,0,out.index);CHECK(f.tx.pump()!=0&&f.tx.r.error);f.tx.shutdown();
}
static void timeoutTests(bool ack) {
  Fixture f;f.start(71);f.peer.output(71,1);f.pump();f.releaseAll();
  f.peer.autoDrainAck=!ack;f.peer.autoDrainLast=ack;
  CHECK(f.tx.beginDrain()==0);f.pump();CHECK(f.tx.drainStatus()==0);
  f.peer.hw.clock+=5000001;CHECK(f.tx.pump()==kErrHfiTimeout&&f.tx.r.error==kErrHfiTimeout);
  CHECK(f.peer.dma.arena==f.peer.arena.data());f.tx.shutdown();
}
static void cancelTests() {
  Fixture f;f.start(51);f.peer.output(51,2);f.pump();SelfTest<Peer>::OutputFrame out;
  CHECK(f.tx.popOutput(out));const auto count=f.tx.r.decoded;
  // Entering shutdown is the engine's cancellation fence. Pending RAW/DPB and
  // loan metadata cannot authorize another success after that fence.
  f.tx.cleanup=true;f.tx.ledger.cancel();f.peer.output(999,2);CHECK(f.tx.pump()==0&&f.tx.r.decoded==count);
  CHECK(f.tx.ledger.stopped&&f.tx.ledger.cancelled==1);
  CHECK(f.tx.shutdown()==0&&f.peer.closes==1&&f.peer.dma.arena==f.peer.arena.data());
}
static void idleTests() {
  Fixture f;f.start(61);f.peer.output(61,1);f.pump();f.releaseAll();f.pump();
  CHECK(f.tx.deadline==UINT64_MAX);f.peer.hw.clock+=90000000;f.pump();CHECK(!f.tx.r.error);f.close();
}
static void admissionPublication() {
  stream::Ledger l;
  l.inputSlots = 2u; // legacy 2-slot fixture mode
  auto *f=l.accept(0x1234,1,false);
  CHECK(f&&f->phase==stream::Phase::Admitting&&l.pending==1);
  CHECK(!l.submit(0x1234,0)); // worker cannot DMA before the dfrm reply exists
  CHECK(l.publish(0x1234)&&!l.publish(0x1234)&&l.submit(0x1234,0));
  CHECK(!l.accept(0x1234,1,false));
  CHECK(l.ebd(0)&&l.freeInput()==1); // exercise both owned HW inputs on the same stream

  auto *failed=l.accept(0x5678,1,false);CHECK(failed&&failed->phase==stream::Phase::Admitting);
  failed->phase=stream::Phase::Emitted; // transport fallback owns this failed enqueue
  CHECK(!l.publish(0x5678)&&!l.submit(0x5678,1));
  l.cancel();CHECK(l.pending==0&&!l.publish(0x5678));
}
// The stall is an explicit model input, not an explanation of firmware behavior.
struct StalledPeer : Peer {
  bool stalled=false;
  int send(unsigned bytes,const char *what) {
    if(stalled)return hfi::write(mem,hfi::kCmdq,tx,bytes,[]{});
    const bool firstInput=tx[9]==Buffers&&tx[16]==Bitstream;
    const int rc=Peer::send(bytes,what);if(firstInput)stalled=true;return rc;
  }
};
struct TimeoutWitness {
  unsigned calls=0;
  session::Observation saved;
  static void capture(void *context,const SelfTest<StalledPeer> &t) {
    auto &s=*static_cast<TimeoutWitness *>(context);++s.calls;s.saved=t.observation();
    CHECK(!t.cleanup&&!t.closeSent&&t.o.stops==0&&t.o.closes==0);
    CHECK(t.o.hw.clock==1000000&&t.r.error==kErrHfiTimeout);
    CHECK(t.o.mem.ld(hfi::qhdr(0)+hfi::kQRead)==739&&t.o.mem.ld(hfi::qhdr(0)+hfi::kQWrite)==1395);
    CHECK(t.history&&t.history->commands.total==59&&t.history->messages.total>=10);
    t.history->commands.print(t.o.hw,"TX");t.history->messages.print(t.o.hw,"RX");
    s.saved.print(t.o.hw,"current");
  }
};
static void firstTimeoutObservationTests() {
  std::vector<uint32_t> referenceUc;
  for(bool hooked:{false,true}) {
    StalledPeer p;Layout l;CHECK(l.init());p.autoEbd=false;
    p.ids.header=3;p.ids.packet=10;
    p.mem.st(hfi::qhdr(0)+hfi::kQRead,113);p.mem.st(hfi::qhdr(0)+hfi::kQWrite,113);
    SelfTest<StalledPeer> t(p,l);TimeoutWitness witness;diagnostic::History history;
    t.streaming=true;t.checkGolden=false;t.expectedPoc=t.psc.poc=0;t.expectedProfile=t.psc.profile=2;t.expectedLevel=t.psc.level=4;
    if(hooked){t.timeoutObserver=TimeoutWitness::capture;t.observerContext=&witness;t.history=&history;}
    CHECK(t.nativeInput(0x56360002,kAccessUnit,sizeof kAccessUnit,1));
    CHECK(t.transaction()==kErrHfiTimeout&&t.r.failedStage==Output&&p.hw.clock==1000000);
    CHECK(t.r.etb==1&&!t.r.ebd&&t.r.psc==1&&!p.dpbs&&!p.ftbs);
    if(!hooked)referenceUc=p.uc;else CHECK(p.uc==referenceUc); // identical HFI bytes/indices, including the failed wait
    CHECK(witness.calls==unsigned(hooked));
    t.fail(kErrHfiTimeout);CHECK(witness.calls==unsigned(hooked));
    if(hooked) {
      CHECK(witness.saved.sid==0x56360002&&witness.saved.ledger.inputOwned[0]&&witness.saved.ledger.pending==1);
      CHECK(p.hw.log.find("V6f TX seq 59 ")!=std::string::npos);
      CHECK(p.hw.log.find("V6f session current sid 56360002")!=std::string::npos);
      CHECK(p.hw.log.find("V6f input current index 0 owned 1 token 1")!=std::string::npos);
    }
    const auto saved=witness.saved;t.shutdown();CHECK(witness.calls==unsigned(hooked));
    CHECK(witness.saved.sid==saved.sid&&witness.saved.r.stage==saved.r.stage); // survives cleanup
  }
}
static void passiveHardwareTests() {
  struct Model {
    Hardware hw;
    struct Power {
      bool on=false;
      bool ccReadable()const{return on;}bool controllerReadable()const{return on;}bool codecReadable()const{return on;}
    } power;
    struct Reads {
      unsigned count=0;
      bool powered=true;
      uint32_t rd(uint64_t pa){CHECK(pa!=kIris+kCpuCsA2hSoftIntClr&&pa!=kIris+kCpuIcSoftInt);++count;return pa==kIris+kCorePowerStatus?(powered?kCorePowered:0):uint32_t(pa);}
    } ops;
    hfi::Mem mem;
  } m;
  diagnostic::Hardware off;off.capture(m);CHECK(!off.cc&&!off.controller&&!off.codec&&!off.queues&&m.ops.count==0);
  std::vector<uint32_t> uc(kUcBytes/4);m.mem.uc=uc.data();hfi::initQueues(m.mem);
  const auto size=kHfiQueueBytes/4;
  m.mem.st(hfi::qhdr(0)+hfi::kQRead,size-2);m.mem.st(hfi::qhdr(0)+hfi::kQWrite,3);
  for(unsigned i=0;i<5;++i)m.mem.st(hfi::qbase(0)+4*((size-2+i)%size),100+i);
  const auto before=uc;m.power.on=true;
  diagnostic::Hardware s;s.capture(m);CHECK(uc==before&&m.ops.count==25);
  CHECK(s.cc&&s.codec&&s.controller&&s.queues&&s.headWords[0]==5&&!s.headWords[1]);
  CHECK(s.head[0][0]==100&&s.head[0][4]==104&&s.core[5]==kIris+kWrapperIntrStatus);
  s.print(m.hw);CHECK(m.hw.log.find("V6f interrupt status ")!=std::string::npos);
  m.ops.powered=false;const auto reads=m.ops.count;diagnostic::Hardware collapsed;collapsed.capture(m);
  CHECK(!collapsed.codec&&collapsed.controller&&m.ops.count==reads+23);
  collapsed.print(m.hw);CHECK(m.hw.log.find("V6f codec idle skipped not-powered-or-readable")!=std::string::npos);
  // Use the same formatter as the native callback for spec-pattern rehearsal.
  Observation previous,current;previous.sid=0x56360001;previous.r.closed=true;previous.r.decoded=1;
  current.sid=0x56360002;current.r.error=kErrHfiTimeout;current.r.failedStage=Output;
  current.r.etb=current.r.psc=1;diagnostic::History history;
  uint32_t packet[24]={96,0x56360002,61,0,0,0,0,1,64,Start,3,0,2,68};
  for(unsigned i=0;i<41;++i)history.commands.add(packet,sizeof packet,0);
  history.messages.add(packet,sizeof packet,0);
  printTimeoutObservation(m.hw,s,previous,current,history);
  CHECK(m.hw.log.find("V6f snapshot begin version 1 error -20 sid 56360002 before-cleanup 1")!=std::string::npos);
  CHECK(m.hw.log.find("V6f snapshot end sid 56360002 before-cleanup 1")!=std::string::npos);
  CHECK(m.hw.log.find("V6f TX seq 1 ")==std::string::npos&&m.hw.log.find("V6f TX seq 41 ")!=std::string::npos);
  CHECK(m.hw.log.size()<32768);
  // Corrupt indices/size must never authorize an out-of-bounds pending-head read.
  m.mem.st(hfi::qhdr(0)+hfi::kQRead,size);diagnostic::Hardware bad;bad.capture(m);CHECK(!bad.headWords[0]);
}
static void invalidateHangGuardTests() {
  using namespace pianovideo::stream;
  // Async accepted frames (and tiles) must still emit a dropped completion on dinv invalidation,
  // while sync frames complete via their original reply (ref: erhai b9aef621).
  Record freeRec{}, asyncQueued{}, asyncSubmitted{}, asyncEmitted{}, syncSubmitted{};
  asyncQueued.phase = Phase::Queued; asyncQueued.sync = false;
  asyncSubmitted.phase = Phase::Submitted; asyncSubmitted.sync = false;
  asyncEmitted.phase = Phase::Emitted; asyncEmitted.sync = false;
  syncSubmitted.phase = Phase::Submitted; syncSubmitted.sync = true;
  CHECK(!exitEmit(freeRec, false) && !exitEmit(freeRec, true));
  CHECK(exitEmit(asyncQueued, false) && exitEmit(asyncSubmitted, false));
  CHECK(!exitEmit(asyncEmitted, false) && !exitEmit(asyncEmitted, true));
  CHECK(!exitEmit(syncSubmitted, false) && exitEmit(syncSubmitted, true));

  // InvalidateGate matches exact (request, type), rejects stray/duplicate replies, and answers dinv once.
  InvalidateGate g;
  uint64_t ans = 0;
  constexpr uint32_t kDbuf = 0x44627566u, kDemt = 0x44656d74u;
  g.workerRunning = true;
  CHECK(g.onRequestSent(100u, kDbuf)); // in-flight Dbuf
  CHECK(!g.onRequestSent(100u, kDbuf)); // duplicate pending rejected
  g.onInvalidate(42u);
  CHECK(!g.takeAnswer(ans)); // worker still running & reply owed
  CHECK(g.onRequestSent(101u, kDemt)); // worker emits dropped Demt on exit
  CHECK(g.onRequestSent(102u, kDemt)); // send-failed request cancelled below
  g.cancelRequest(102u, kDemt);
  CHECK(g.unanswered == 2u);
  g.onWorkerExit();
  CHECK(!g.takeAnswer(ans)); // 2 replies still owed
  // Stray / wrong-type replies must not decrement unanswered or release dinv prematurely.
  CHECK(!g.onGuestReply(999u, kDbuf) && g.unanswered == 2u);
  CHECK(!g.onGuestReply(100u, kDemt) && g.unanswered == 2u);
  CHECK(g.onGuestReply(100u, kDbuf) && !g.takeAnswer(ans)); // 1 reply still owed
  CHECK(!g.onGuestReply(100u, kDbuf) && g.unanswered == 1u); // duplicate rejected
  CHECK(g.onGuestReply(101u, kDemt) && g.takeAnswer(ans) && ans == 42u);
  CHECK(!g.takeAnswer(ans)); // answered exactly once
  CHECK(!g.onGuestReply(101u, kDemt));  // extra unsolicited reply rejected
}
static void unpreparedDrainTests() {
  using namespace pianovideo::stream;
  // Z60: live Z59c hit stage 71 status -22 when VTDecoderXPCService sent dfin
  // after dsta/dcop with zero frames queued (admitted slot, unprepared decoder).
  CHECK(shouldSkipNativeDrain(0u, false, false));
  CHECK(shouldSkipNativeDrain(1446379525u, false, false));
  CHECK(!shouldSkipNativeDrain(1446379525u, true, false));
  CHECK(!shouldSkipNativeDrain(1446379525u, false, true)); // ZcDisabled path submits lazily
  CHECK(!shouldSkipNativeDrain(1446379525u, true, true));

  CHECK(unpreparedDrainResult(false, true, false) == 0);
  CHECK(unpreparedDrainResult(false, true, true) == 1);
  CHECK(unpreparedDrainResult(true, false, false) == 0);
  CHECK(unpreparedDrainResult(true, false, true) == 1);
  CHECK(unpreparedDrainResult(false, false, false) == -22);
  CHECK(unpreparedDrainResult(false, false, true) == -22);

  SessionScheduler sched;
  SessionBudgetReq req{};
  req.width = 1920u; req.height = 1080u; req.codedW = 1920u; req.codedH = 1088u;
  req.wiredBytes = 64u * 1024u * 1024u; req.arenaBytes = 64u * 1024u * 1024u;
  req.zcSlotStride = 4u * 1024u * 1024u;
  uint32_t sid = 0; unsigned slot = 0;
  CHECK(sched.admit(req, 1000ull, &sid, &slot) == AdmitError::Ok && sid != 0u);
  // Reserved slot with no prepared NativeSession still owns sid -> clean idle drain.
  CHECK(sched.owns(sid));
  CHECK(unpreparedDrainResult(false, sched.owns(sid), false) == 0);
  CHECK(unpreparedDrainResult(false, sched.owns(sid), true) == 1);
  // After closing, sid is no longer owned -> returns -22 (-EINVAL).
  CHECK(sched.closing(sid, false, &slot) == 0);
  sched.closed(slot, false);
  CHECK(!sched.owns(sid));
  CHECK(unpreparedDrainResult(false, sched.owns(sid), false) == -22);
  CHECK(unpreparedDrainResult(false, sched.owns(sid), true) == -22);
}
static void zcDrainAndBframeStage6Tests() {
  // 1. Single ZC buffer + Drain replay (56360010):
  //    Slot 0 carries frame 1 without LAST. releaseOutput must NOT requeue slot 0 (guest owns it),
  //    r.last must NOT be faked, zcDrainNeedsBuffer() signals a spare/Dbuf is required, and queueing
  //    slot 1 completes Drain via empty LAST without a 5s -20 timeout.
  {
    Fixture f;
    f.peer.autoDrainLast = false;
    const uint32_t zcCap = kRawBytes;
    f.tx.zcSlots[0] = {0x28000000u, zcCap, zcCap, true, false, false, false};
    f.tx.zcSlots[1] = {0x29000000u, zcCap, zcCap, true, false, false, false};
    f.tx.zcSlots[2] = {0x2a000000u, zcCap, zcCap, true, false, false, false};
    CHECK(f.tx.queueZcRaw(0, zcCap) == 0);
    CHECK(f.tx.zcSlots[0].queued && f.tx.zcSlots[0].deferred);
    f.start(1);
    CHECK(f.peer.zcFtbs == 1u && f.peer.ftbs == 0u && !f.tx.zcSlots[0].deferred);
    CHECK(f.tx.beginDrain() == 0);
    f.pump();
    CHECK(f.tx.r.drainAck && !f.tx.r.last && !f.tx.zcDrainNeedsBuffer());
    // Frame 1 arrives in the only queued ZC slot WITHOUT LAST (0x10000000).
    f.peer.zcOutput(0, 1, 0x81u, 0u, zcCap);
    f.pump();
    CHECK(!f.tx.r.error && f.tx.r.decoded == 1 && f.tx.drainStatus() == 0);
    CHECK(f.tx.zcDrainNeedsBuffer());
    SelfTest<Peer>::OutputFrame out;
    CHECK(f.tx.popOutput(out) && out.zc && out.index == 0 && out.token == 1);
    CHECK(f.tx.releaseOutput(out.index, out.token, true) == 0);
    // Ownership invariant: guest-owned slot 0 was NOT requeued.
    CHECK(f.peer.zcFtbs == 1u && !f.tx.zcSlots[0].queued && !f.tx.zcSlots[0].held);
    CHECK(!f.tx.r.last && f.tx.zcDrainNeedsBuffer());
    // Queue slot 1 immediately (sent straight to VPU30 during Drain) and return empty LAST.
    CHECK(f.tx.queueZcRaw(1, zcCap) == 0);
    CHECK(f.peer.zcFtbs == 2u && f.tx.zcSlots[1].queued && !f.tx.zcSlots[1].deferred && !f.tx.zcDrainNeedsBuffer());
    f.peer.zcOutput(1, 0, 0u, 0x10000000u, 0u);
    CHECK(f.tx.pump() == 0 && !f.tx.r.error && f.tx.r.last && f.tx.drainStatus() == 1);
    CHECK(f.tx.ledger.paused && !f.tx.zcSlots[1].queued && !f.tx.zcSlots[1].held);
    // Z67c live catch (56360006): sitting paused >5s after Drain ACK+LAST must NOT fire -20 at phase 7.
    CHECK(f.tx.r.stage == Draining && f.tx.ledger.inputsEmpty());
    f.peer.hw.clock += 10000000;
    CHECK(f.tx.pump() == 0 && f.tx.deadline == UINT64_MAX && !f.tx.r.error);
    // Deferred ZC slot on post-drain resume: slot 1 already in VPU (queued=true, deferred=false)
    // must NOT be double-sent on resume, while slot 2 (queued while paused, deferred=true) IS sent.
    f.tx.zcSlots[1].queued = true; f.tx.zcSlots[1].deferred = false; f.peer.zcPending[1] = true;
    CHECK(f.tx.queueZcRaw(2, zcCap) == 0 && f.tx.zcSlots[2].deferred);
    const uint8_t au[] = {0, 0, 0, 1, 0x41, 0x9a, 0x22};
    CHECK(f.tx.streamSubmit(au, sizeof au, 2) == 0);
    CHECK(f.peer.zcFtbs == 3u && !f.tx.zcSlots[2].deferred && f.tx.zcSlots[2].queued);
    f.peer.zcOutput(2, 2, 0x81u, 0u, zcCap);
    f.pump();
    CHECK(f.tx.popOutput(out) && out.zc && out.index == 2 && out.token == 2);
    CHECK(f.tx.releaseOutput(out.index, out.token, true) == 0);
    f.close();
  }
  // 1b. Genuine hung ZC Drain (ACK received, LAST never arrives) still times out -20 at stage 7.
  //     Also verify drainReady() (ACK+LAST while consumer still holds final frame) suspends deadline.
  {
    Fixture f;
    f.peer.autoDrainLast = false;
    const uint32_t zcCap = kRawBytes;
    f.tx.zcSlots[0] = {0x28000000u, zcCap, zcCap, true, false, false, false};
    f.tx.zcSlots[1] = {0x29000000u, zcCap, zcCap, true, false, false, false};
    CHECK(f.tx.queueZcRaw(0, zcCap) == 0 && f.tx.queueZcRaw(1, zcCap) == 0);
    f.start(1);
    CHECK(f.tx.beginDrain() == 0);
    f.pump();
    CHECK(f.tx.r.drainAck && !f.tx.r.last && f.tx.ledger.draining);
    f.peer.hw.clock += 5000001;
    CHECK(f.tx.pump() == kErrHfiTimeout && f.tx.r.error == kErrHfiTimeout && f.tx.r.failedStage == Draining);
    f.tx.shutdown();
  }
  {
    Fixture f;
    f.peer.autoDrainLast = false;
    const uint32_t zcCap = kRawBytes;
    f.tx.zcSlots[0] = {0x28000000u, zcCap, zcCap, true, false, false, false};
    CHECK(f.tx.queueZcRaw(0, zcCap) == 0);
    f.start(1);
    CHECK(f.tx.beginDrain() == 0);
    f.pump();
    // Return frame 1 WITH LAST, keep it held by consumer (>5s before releaseOutput).
    f.peer.zcOutput(0, 1, 0x81u, 0x10000000u, zcCap);
    CHECK(f.tx.pump() == 0 && f.tx.ledger.drainReady() && !f.tx.ledger.paused);
    f.peer.hw.clock += 10000000;
    CHECK(f.tx.pump() == 0 && f.tx.deadline == UINT64_MAX && !f.tx.r.error);
    SelfTest<Peer>::OutputFrame out;
    CHECK(f.tx.popOutput(out) && f.tx.releaseOutput(out.index, out.token, true) == 0);
    CHECK(f.tx.drainStatus() == 1 && f.tx.ledger.paused);
    f.close();
  }
  // 1c. Bug B regression (5636000b/5636000d): session opened in arena-RAW mode (zc=0) must
  //     refuse queueZcRaw() mid-session (-16) so zcMode stays false and arena RAW buffers
  //     continue to be requeued across releaseOutput() and post-drain resume.
  {
    Fixture f;
    f.start(1);
    CHECK(f.tx.rawStarted && !f.tx.zcMode);
    f.tx.zcSlots[0] = {0x28000000u, kRawBytes, kRawBytes, true, false, false, false};
    CHECK(f.tx.queueZcRaw(0, kRawBytes) == -16);
    CHECK(!f.tx.zcMode && !f.tx.zcSlots[0].queued && f.peer.zcFtbs == 0u);
    f.peer.output(1, 2);
    f.pump();
    const unsigned ftbsBefore = f.peer.ftbs;
    f.releaseAll();
    CHECK(f.peer.ftbs == ftbsBefore + 1u); // arena RAW buffer was requeued
    f.drain();
    const uint8_t au[] = {0, 0, 0, 1, 0x41, 0x9a, 0x22};
    const unsigned ftbsBeforeResume = f.peer.ftbs;
    CHECK(f.tx.streamSubmit(au, sizeof au, 2) == 0);
    CHECK(f.peer.drainRawResume == 1u && f.peer.ftbs > ftbsBeforeResume); // arena RAW requeued on resume
    f.peer.output(2, 2); f.pump(); f.releaseAll();
    f.close();
  }
  // 1d. Z67d live regression (56360009): Drain -> empty LAST -> Resume -> 7 ETBs.
  //     After Drain completes via empty LAST on slot 1 (0x3e9) and a second Drain completes
  //     via empty LAST on slot 9 (0x3f1), resuming and submitting 7 ETBs (0x706..0x70c) must
  //     see live zcQueued == 0 (never drifted >= wantPrefetch), actively queue port 2 ZC buffers
  //     via shouldPrefetchZc/queueZcRaw, and decode all 7 frames without stalling -20 at stage 6.
  {
    Fixture f;
    f.peer.autoDrainLast = false;
    const uint32_t zcCap = kRawBytes;
    for (unsigned s = 0; s < 12; ++s)
      f.tx.zcSlots[s] = {0x28000000u + s * 0x01000000u, zcCap, zcCap, true, false, false, false};
    auto liveZcQueued = [&] {
      unsigned n = 0;
      for (unsigned i = 0; i < stream::ZcSlots; ++i)
        if (f.tx.zcSlots[i].queued) ++n;
      return n;
    };
    // Drain 1: frame 1 in slot 0, empty LAST in slot 1.
    CHECK(f.tx.queueZcRaw(0, zcCap) == 0 && f.tx.queueZcRaw(1, zcCap) == 0);
    f.start(1);
    CHECK(f.tx.beginDrain() == 0); f.pump();
    f.peer.zcOutput(0, 1, 0x81u, 0u, zcCap); f.pump();
    SelfTest<Peer>::OutputFrame out;
    CHECK(f.tx.popOutput(out) && f.tx.releaseOutput(out.index, out.token, true) == 0);
    f.peer.zcOutput(1, 0, 0u, 0x10000000u, 0u); f.pump();
    CHECK(f.tx.drainStatus() == 1 && f.tx.ledger.paused && liveZcQueued() == 0u);
    // Drain 2: resume, frame 0x3e in slot 11, empty LAST in slot 9.
    const uint8_t au[] = {0, 0, 0, 1, 0x41, 0x9a, 0x22};
    CHECK(f.tx.streamSubmit(au, sizeof au, 0x3eu) == 0);
    CHECK(f.tx.queueZcRaw(11, zcCap) == 0 && f.tx.queueZcRaw(9, zcCap) == 0);
    CHECK(f.tx.beginDrain() == 0); f.pump();
    f.peer.zcOutput(11, 0x3eu, 0x81u, 0u, zcCap); f.pump();
    CHECK(f.tx.popOutput(out) && f.tx.releaseOutput(out.index, out.token, true) == 0);
    f.peer.zcOutput(9, 0, 0u, 0x10000000u, 0u); f.pump();
    CHECK(f.tx.drainStatus() == 1 && f.tx.ledger.paused && liveZcQueued() == 0u);
    // Pause 4.68s (matches 100624915 -> 105306123): stays alive.
    f.peer.hw.clock += 4681208ull;
    CHECK(f.tx.pump() == 0 && f.tx.deadline == UINT64_MAX && !f.tx.r.error);
    // Resume and submit 7 ETBs (0x706..0x70c): port 2 ZC buffers MUST be queued and decoded.
    const unsigned zcFtbsBefore = f.peer.zcFtbs;
    for (unsigned i = 0; i < 7; ++i) {
      const uint64_t tok = 0x706ull + i;
      CHECK(stream::shouldPrefetchZc(true, liveZcQueued(), 4u, true, i > 0, false, false, false, false));
      CHECK(f.tx.queueZcRaw(i, zcCap) == 0);
      CHECK(f.tx.streamSubmit(au, sizeof au, tok) == 0);
      f.peer.zcOutput(i, tok, 0x81u, 0u, zcCap);
      f.pump();
      CHECK(f.tx.popOutput(out) && out.zc && out.token == tok);
      CHECK(f.tx.releaseOutput(out.index, out.token, true) == 0);
    }
    CHECK(f.peer.zcFtbs == zcFtbsBefore + 7u && !f.tx.r.error && f.tx.ledger.pending == 0);
    CHECK(liveZcQueued() == 0u);
    f.close();
  }
  // 1e. Z67e live regression (56360008): 4K H.264 4-frame B-pyramid (I->P->b-ref->B->B->P)
  //     requires 4 Bitstream input slots (Inputs=4) so holding EBDs on two consecutive B-frames
  //     (1801, 1802) does not block submitting 1803 (P). VP9 & 8K stay at 2 input slots.
  {
    CHECK(session::streamInputsFor(Codec::Avc, 3840u, 2160u) == 4u);
    CHECK(session::streamInputsFor(Codec::Hevc, 3840u, 2160u) == 4u);
    CHECK(session::streamInputsFor(Codec::Av1, 3840u, 2160u) == 4u);
    CHECK(session::streamInputsFor(Codec::Hevc, 3840u, 2160u, true) == 3u);
    CHECK(session::streamInputsFor(Codec::Vp9, 3840u, 2160u) == 2u);
    CHECK(session::streamInputsFor(Codec::Hevc, 7680u, 4320u) == 2u);
    Layout l4k;
    CHECK(l4k.init(Codec::Avc, 3840u, 2160u, 7u, 0u, 0u, false, true, true));
    CHECK(l4k.find(Bitstream, 0) && l4k.find(Bitstream, 1) && l4k.find(Bitstream, 2) && l4k.find(Bitstream, 3));
    CHECK(!l4k.find(Bitstream, 4));
    // Verify 4-slot ledger allows submitting 1803 (P) while 1801 (B) and 1802 (B) hold EBDs.
    stream::Ledger l;
    CHECK(l.inputSlots == 4u);
    CHECK(l.accept(1801) && l.submit(1801, unsigned(l.freeInput())));
    CHECK(l.accept(1802) && l.submit(1802, unsigned(l.freeInput())));
    CHECK(l.freeInput() == 2); // NOT -1!
    CHECK(l.accept(1803) && l.submit(1803, 2u));
    CHECK(l.accept(1804) && l.submit(1804, 3u));
    CHECK(l.freeInput() == -1 && !l.inputsEmpty());
    CHECK(l.ebd(0) && l.ebd(1) && l.ebd(2) && l.ebd(3) && l.inputsEmpty());
  }
  // 2. Stage 6 Output watchdog with B-frame DPB hold (56360011 shape: ETB 13 / EBD 13 / decoded 11):
  //    With all EBDs returned (inputsEmpty == true), 2 B-frames held in DPB must suspend the 5s watchdog.
  //    Back-pressured streamSubmit must leave deadline untouched. A genuinely hung ETB still times out.
  {
    Fixture f;
    f.start(1);
    f.pump();
    const uint8_t au[] = {0, 0, 0, 1, 0x41, 0x9a, 0x22};
    for (unsigned tok = 2; tok <= 13; ++tok) {
      CHECK(f.tx.streamSubmit(au, sizeof au, tok) == 0);
      f.pump();
      if (tok <= 12) {
        f.peer.output(tok - 1, 2);
        f.pump();
        f.releaseAll();
      }
    }
    CHECK(f.tx.r.etb == 13 && f.tx.r.ebd == 13 && f.tx.r.decoded == 11);
    CHECK(f.tx.ledger.pending == 2 && f.tx.ledger.inputsEmpty() && f.tx.r.stage == Output);
    f.peer.hw.clock += 10000000;
    CHECK(f.tx.pump() == 0 && f.tx.deadline == UINT64_MAX && !f.tx.r.error);
    // Fill remaining 6 credits (pending=8), verify back-pressure returns 1 without arming deadline.
    for (unsigned tok = 14; tok <= 19; ++tok) {
      CHECK(f.tx.streamSubmit(au, sizeof au, tok) == 0);
      f.pump();
    }
    CHECK(f.tx.ledger.pending == stream::Credits && f.tx.deadline == UINT64_MAX);
    CHECK(f.tx.streamSubmit(au, sizeof au, 20) == 1 && f.tx.deadline == UINT64_MAX && f.tx.r.etb == 19);
    // Retire one frame and send a genuinely hung ETB (no EBD) -> 5s stage 6 timeout fires -20.
    f.peer.output(12, 2); f.pump(); f.releaseAll();
    f.peer.autoEbd = false;
    CHECK(f.tx.streamSubmit(au, sizeof au, 20) == 0);
    CHECK(!f.tx.ledger.inputsEmpty() && f.tx.deadline != UINT64_MAX);
    f.peer.hw.clock += 5000001;
    CHECK(f.tx.pump() == kErrHfiTimeout && f.tx.r.error == kErrHfiTimeout && f.tx.r.failedStage == Output);
    f.tx.shutdown();
  }
}
static void publishedWindowAndHeldCleanupTests() {
  // Stream 60 async frames through PublishedWindow = 4 (Credits = 8).
  // Frames beyond 4 stay Admitting, answer FIFO via nextAdmission(), never hit -12903.
  stream::Ledger l;
  uint64_t nextIn = 1, nextOut = 1;
  uint64_t pendingReplies[stream::Credits] = {};
  unsigned pendingCount = 0, totalPublished = 0, totalRetired = 0;
  auto admitPending = [&]() {
    while (l.replyReady()) {
      auto *f = l.nextAdmission();
      if (!f) break;
      CHECK(f->token == nextOut);
      CHECK(l.publish(f->token));
      ++totalPublished;
      CHECK(l.published() <= stream::PublishedWindow);
      CHECK(l.submit(f->token, unsigned(l.freeInput())));
      pendingReplies[pendingCount++] = f->token;
      ++nextOut;
    }
  };
  while (totalRetired < 60u) {
    while (nextIn <= 60u && l.pending < stream::Credits) {
      auto *f = l.accept(nextIn, 1u, false);
      CHECK(f != nullptr);
      CHECK(f->phase == stream::Phase::Admitting);
      ++nextIn;
      admitPending();
      CHECK(l.published() <= stream::PublishedWindow);
    }
    if (nextIn <= 60u && l.pending == stream::Credits) {
      unsigned admitting = 0;
      for (const auto &f : l.frames)
        if (f.phase == stream::Phase::Admitting) ++admitting;
      CHECK(admitting == stream::Credits - stream::PublishedWindow);
      CHECK(!l.replyReady());
    }
    CHECK(pendingCount > 0);
    const uint64_t doneTok = pendingReplies[0];
    for (unsigned i = 1; i < pendingCount; ++i) pendingReplies[i - 1] = pendingReplies[i];
    --pendingCount;
    // Complete EBD for any input holding doneTok, then emit & retire.
    for (unsigned i = 0; i < l.inputSlots; ++i)
      if (l.inputOwned[i] && l.inputToken[i] == doneTok) CHECK(l.ebd(i));
    auto *f = l.find(doneTok);
    CHECK(f != nullptr && f->phase == stream::Phase::Submitted);
    f->phase = stream::Phase::Emitted;
    CHECK(l.retire(doneTok));
    ++totalRetired;
    admitPending();
    CHECK(l.published() <= stream::PublishedWindow);
  }
  CHECK(l.pending == 0 && totalPublished == 60u && totalRetired == 60u);

  // heldCleanupPlan() on invalidation: (,err=-12911, ,inf=0), marks Emitted so exitEmit skips.
  {
    stream::Record r{101, 1, 1u, stream::Phase::Admitting, false, 0, 0};
    const auto plan = stream::heldCleanupPlan(true, stream::kVtDecodeError);
    CHECK(!plan.admit && plan.error == stream::kVtDecodeError && plan.info == 0u);
    stream::completeHeldReply(r, plan, true);
    CHECK(r.phase == stream::Phase::Emitted && !stream::exitEmit(r, false));
  }
  // heldCleanupPlan() on decode failure: (,err=0, ,inf=1), leaves Admitting for exitEmit Demt.
  {
    stream::Record r{102, 2, 1u, stream::Phase::Admitting, false, 0, 0};
    const auto plan = stream::heldCleanupPlan(false, stream::kVtDecodeError);
    CHECK(plan.admit && plan.error == 0 && plan.info == 1u);
    stream::completeHeldReply(r, plan, true);
    CHECK(r.phase == stream::Phase::Admitting && stream::exitEmit(r, false));
    // If send fails, fall back to Emitted so no duplicate Demt is emitted.
    stream::completeHeldReply(r, plan, false);
    CHECK(r.phase == stream::Phase::Emitted && !stream::exitEmit(r, false));
  }
}
static void z67hJoinDfinAndOrderedDropTests() {
  // 1. Join-only dfin barrier (joinFinishReady): completes only when pending==0 and no active/queued/guest/rejected work remains.
  CHECK(stream::joinFinishReady(0, false, false, false, false, false));
  CHECK(!stream::joinFinishReady(1, false, false, false, false, false));
  CHECK(!stream::joinFinishReady(0, true, false, false, false, false));
  CHECK(!stream::joinFinishReady(0, false, true, false, false, false));
  CHECK(!stream::joinFinishReady(0, false, false, true, false, false));
  CHECK(!stream::joinFinishReady(0, false, false, false, true, false));
  CHECK(!stream::joinFinishReady(0, false, false, false, false, true));

  // 2. Post-dfin non-IDR DPB preservation: join-only dfin never sends HFI_CMD_DRAIN and never resets DPB,
  //    so subsequent non-IDR P/B frames decode cleanly without a session restart or IDR keyframe.
  {
    Fixture f;
    f.start(100);
    f.peer.output(100, 2);
    f.pump();
    f.releaseAll();
    const uint8_t pSlice[] = {0, 0, 0, 1, 0x41, 0x9a, 0x22};
    CHECK(f.tx.streamSubmit(pSlice, sizeof pSlice, 101) == 0);
    f.pump();
    CHECK(!stream::joinFinishReady(f.tx.ledger.pending, false, false, false, false, false));
    f.peer.output(101, 2);
    f.pump();
    f.releaseAll();
    // Join barrier reached: zero HFI_CMD_DRAIN sent, session stays in Output with DPB live.
    CHECK(stream::joinFinishReady(f.tx.ledger.pending, false, false, false, false, false));
    CHECK(!f.tx.ledger.draining && !f.tx.r.drainAck && !f.tx.r.last && f.tx.r.stage == Output);
    // Subsequent non-IDR P/B frames continue decoding seamlessly on the same DPB!
    CHECK(f.tx.streamSubmit(pSlice, sizeof pSlice, 102) == 0);
    CHECK(f.tx.streamSubmit(pSlice, sizeof pSlice, 103) == 0);
    f.pump();
    f.peer.output(102, 2);
    f.peer.output(103, 2);
    f.pump();
    SelfTest<Peer>::OutputFrame out;
    CHECK(f.tx.popOutput(out) && out.token == 102 && out.bytes == kRawBytes && out.index != ~0u);
    CHECK(f.tx.releaseOutput(out.index, out.token) == 0);
    CHECK(f.tx.popOutput(out) && out.token == 103 && out.bytes == kRawBytes && out.index != ~0u);
    CHECK(f.tx.releaseOutput(out.index, out.token) == 0);
    CHECK(f.tx.ledger.pending == 0 && !f.tx.r.error);
    f.drain();
    f.close();
  }

  // 3. Ordered droppedNoOutput via Ledger::hasEarlierPending(serial):
  //    a dropped frame (e.g. HEVC RASL after CRA->BLA) must never jump ahead of earlier in-flight frames.
  {
    stream::Ledger l;
    auto *f0 = l.accept(200); CHECK(f0 != nullptr);
    const uint64_t s0 = f0->serial;
    auto *f1 = l.accept(201); CHECK(f1 != nullptr);
    const uint64_t s1 = f1->serial;
    auto *f2 = l.accept(202); CHECK(f2 != nullptr);
    const uint64_t s2 = f2->serial;
    CHECK(s0 < s1 && s1 < s2);
    // f0 is earlier than f1 -> f1 (droppedNoOutput) MUST wait.
    CHECK(!l.hasEarlierPending(s0));
    CHECK(l.hasEarlierPending(s1));
    CHECK(l.hasEarlierPending(s2));
    // Once f0 retires, f1 has no earlier pending frames and can emit its no-output Demt strictly in order!
    f0->phase = stream::Phase::Emitted;
    CHECK(l.retire(200));
    CHECK(!l.hasEarlierPending(s1));
    CHECK(l.hasEarlierPending(s2));
    f1->phase = stream::Phase::Emitted;
    CHECK(l.retire(201));
    CHECK(!l.hasEarlierPending(s2));
    f2->phase = stream::Phase::Emitted;
    CHECK(l.retire(202));
    CHECK(l.pending == 0);
  }

  // 4. 0x0300016a (HFI_PROP_NO_OUTPUT), kFlagNoShow (hidden VP9/AV1 alt-ref), and showExisting (!picture && bytes >= rawNeed).
  {
    Fixture f;
    f.start(300);
    f.peer.output(300, 2);
    f.pump();
    f.releaseAll();
    f.tx.codec = Codec::Av1;

    // 4a. Firmware emits 0x0300016a (HFI_PROP_NO_OUTPUT) alongside port 1 EBD.
    const uint8_t hiddenAu[] = {0, 0, 0, 1, 0x41, 0x9a, 0x33};
    f.peer.autoEbd = false;
    CHECK(f.tx.streamSubmit(hiddenAu, sizeof hiddenAu, 301) == 0);
    unsigned pendingSlot = 0;
    while (pendingSlot < f.peer.inputPending.size() && !f.peer.inputPending[pendingSlot]) ++pendingSlot;
    CHECK(pendingSlot < f.peer.inputPending.size());
    auto ev = f.peer.inputs[pendingSlot];
    ev[7] = ev[8] = ev[9] = 0;
    ev[10] = 0;
    f.peer.inputPending[pendingSlot] = false;
    f.peer.reply({Peer::packet(0x0300016au, 0, 1, 0), Peer::packet(Buffers, 0, 1, 5, ev)});
    f.pump();
    SelfTest<Peer>::OutputFrame out;
    CHECK(f.tx.popOutput(out) && out.token == 301 && out.index == ~0u && out.bytes == 0u);
    CHECK(f.tx.releaseNoOutput(out.token) == 0 && f.tx.ledger.pending == 0);

    // 4b. Host marks standalone hidden AV1/VP9 AU with shown=false (kFlagNoShow) -> port 2 FBD with bytes=0 completes cleanly.
    f.peer.autoEbd = true;
    CHECK(f.tx.streamSubmit(hiddenAu, sizeof hiddenAu, 302, /*shown=*/false) == 0);
    f.pump();
    const unsigned riHidden = f.peer.freeRaw();
    CHECK(riHidden < f.peer.raws.size());
    auto rbHidden = f.peer.raws[riHidden];
    f.peer.rawPending[riHidden] = false;
    rbHidden[7] = 0u; rbHidden[8] = 302u; rbHidden[9] = 0u; rbHidden[10] = 0u;
    f.peer.reply({Peer::packet(Buffers, 0, 2, 5, rbHidden)});
    f.pump();
    CHECK(f.tx.popOutput(out) && out.token == 302 && out.index == riHidden && out.bytes == 0u);
    CHECK(f.tx.releaseOutput(out.index, out.token) == 0 && f.tx.ledger.pending == 0);

    // 4c. showExisting: port 2 FBD carries full frame bytes with NO 0x03000162 picture-type packet.
    CHECK(f.tx.streamSubmit(hiddenAu, sizeof hiddenAu, 303, /*shown=*/true) == 0);
    f.pump();
    const unsigned ri = f.peer.freeRaw();
    CHECK(ri < f.peer.raws.size());
    auto rb = f.peer.raws[ri];
    f.peer.rawPending[ri] = false;
    rb[7] = kRawBytes; rb[8] = 303u; rb[9] = 0u; rb[10] = 0u;
    f.peer.reply({Peer::packet(Buffers, 0, 2, 5, rb)});
    f.pump();
    CHECK(f.tx.popOutput(out) && out.token == 303 && out.index == ri && out.bytes == kRawBytes);
    CHECK(f.tx.releaseOutput(out.index, out.token) == 0 && f.tx.ledger.pending == 0);

    f.drain();
    f.close();
  }
}
static void boundedDfinAndAdmissionDeadlineTests() {
  // 1. Bounded dfin join-only timeout (kJoinFinishTimeoutMs = 3000 ms) prevents an abnormal/wedged
  //    B-frame from hanging VTDecompressionSessionFinishDelayedFrames indefinitely.
  static_assert(stream::kJoinFinishTimeoutMs >= 2000u && stream::kJoinFinishTimeoutMs <= 3000u);
  CHECK(stream::kJoinFinishTimeoutMs == 3000u);
  CHECK(!stream::joinFinishExpired(false, 1000u, 5000u));
  CHECK(!stream::joinFinishExpired(true, 0u, 5000u));
  CHECK(!stream::joinFinishExpired(true, 4000u, 3999u));
  CHECK(stream::joinFinishExpired(true, 4000u, 4000u));
  CHECK(stream::joinFinishExpired(true, 4000u, 4500u));

  // Simulate wedged B-frame during join-only dfin: EBD completes (inputsEmpty()==true, so stage-6
  // ETB watchdog is disarmed), yet pending stays 1 because firmware never outputs the B-frame.
  {
    Fixture f;
    f.start(400);
    f.peer.output(400, 2);
    f.pump();
    f.releaseAll();
    const uint8_t bSlice[] = {0, 0, 0, 1, 0x41, 0x9a, 0x44};
    CHECK(f.tx.streamSubmit(bSlice, sizeof bSlice, 401) == 0);
    f.pump();
    CHECK(f.tx.ledger.pending == 1 && f.tx.ledger.inputsEmpty() && f.tx.deadline == UINT64_MAX);
    const uint64_t dfinStartMs = f.peer.hw.clock / 1000u;
    const uint64_t dfinDeadlineMs = dfinStartMs + stream::kJoinFinishTimeoutMs;
    CHECK(!stream::joinFinishReady(f.tx.ledger.pending, false, false, false, false, false));
    CHECK(!stream::joinFinishExpired(true, dfinDeadlineMs, dfinStartMs + 2500u));
    // Clock reaches bounded join finish deadline -> worker aborts cleanly instead of hanging forever.
    f.peer.hw.clock += stream::kJoinFinishTimeoutMs * 1000u;
    const uint64_t nowMs = f.peer.hw.clock / 1000u;
    CHECK(stream::joinFinishExpired(true, dfinDeadlineMs, nowMs));
    auto *wedged = f.tx.ledger.find(401);
    CHECK(wedged != nullptr && stream::exitEmit(*wedged, false));
    CHECK(stream::externalDecodeError(stream::kVtDecodeError) == stream::kVtDecodeError);
    f.tx.ledger.cancel();
    CHECK(f.tx.ledger.pending == 0 && f.tx.ledger.cancelled == 1);
    f.close();
  }

  // 2. Deferred async dfrm admission deadline raised from 900 ms to 3000 ms (matching slow seek /
  //    4K HDR first-frame budget) while still timing out genuine hangs.
  static_assert(stream::kDeferredAdmissionTimeoutMs >= 2500u && stream::kDeferredAdmissionTimeoutMs <= 3000u);
  CHECK(stream::kDeferredAdmissionTimeoutMs == 3000u);
  const uint64_t t0 = 10000u;
  const uint64_t admitDeadline = t0 + stream::kDeferredAdmissionTimeoutMs;
  CHECK(!stream::deferredAdmissionExpired(0u, admitDeadline, t0 + 9999u));
  CHECK(!stream::deferredAdmissionExpired(55u, 0u, t0 + 9999u));
  // Previously 900 ms killed legitimate slow seeks / 4K HDR cold-starts; 900 ms and 2500 ms MUST survive.
  CHECK(!stream::deferredAdmissionExpired(55u, admitDeadline, t0 + 900u));
  CHECK(!stream::deferredAdmissionExpired(55u, admitDeadline, t0 + 2500u));
  CHECK(!stream::deferredAdmissionExpired(55u, admitDeadline, admitDeadline - 1u));
  // Real hang at/past 3000 ms still triggers timeout recovery cleanly.
  CHECK(stream::deferredAdmissionExpired(55u, admitDeadline, admitDeadline));
  CHECK(stream::deferredAdmissionExpired(55u, admitDeadline, admitDeadline + 500u));
}
int main() {
  fallbackRawTests();
  firstTimeoutObservationTests();passiveHardwareTests();
  ancillaryPictureTests();
  finishDispositionTests();
  unpreparedDrainTests();
  admissionPublication();
  profileAbiTests();
  ledgerTests();guestTests();ownerTests();persistentTests();firstPscTests();omittedPscTests();delayedGuestTests();drainPictureTests();noOutputTests();corruptPictureTests();capacityTests();
  pausedWatchdogResumeAndDrainTests();
  zcPrefetchAndErrorMappingTests();
  zcDrainAndBframeStage6Tests();
  publishedWindowAndHeldCleanupTests();
  z67hJoinDfinAndOrderedDropTests();
  boundedDfinAndAdmissionDeadlineTests();
  invalidateHangGuardTests();
  for(unsigned i=0;i<16;++i)negativeTests(i);
  staleRetiredTests();timeoutTests(true);timeoutTests(false);cancelTests();idleTests();
  std::printf("V6 persistent host: %s (real HFI parser/ledger; scripted peer, never hardware evidence)\n",failures?"FAIL":"PASS");return failures?1:0;
}
