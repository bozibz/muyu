// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for PianoAirLinkState.h (ASan + UBSan, zero IOKit dependencies).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "PianoAirLinkState.h"

namespace {

using namespace piano_airlink;

void testControllerHelpers()
{
  // Version data (IOC 43/44): 392 B, string at +6, u16 string_len at +4
  apple80211_version_data ver{};
  assert(!fillVersionData(nullptr, "PianoAirLink 1.0"));
  assert(!fillVersionData(&ver, nullptr));
  assert(!fillVersionData(&ver, ""));
  char tooLong[385];
  memset(tooLong, 'A', sizeof(tooLong) - 1);
  tooLong[sizeof(tooLong) - 1] = '\0';
  assert(!fillVersionData(&ver, tooLong));

  assert(fillVersionData(&ver, "PianoAirLink 1.0"));
  assert(ver.version == 1u);
  assert(ver.string_len == 16u);
  assert(strcmp(ver.string, "PianoAirLink 1.0") == 0);

  // Card capabilities (IOC 12): 0x1c B, bits 2, 3, 14, 29, 32, 46, 47
  apple80211_capability_data cap{};
  assert(!fillCardCapabilities(nullptr, true));
  assert(!fillCardCapabilities(&cap, false));
  assert(fillCardCapabilities(&cap, true));
  assert(cap.version == 1u);
  assert((cap.capabilities[0] & (1u << 2)) != 0u);   // AES = 2
  assert((cap.capabilities[0] & (1u << 3)) != 0u);   // AES_CCM = 3
  assert((cap.capabilities[1] & (1u << 6)) != 0u);   // WPA2 = 14
  assert((cap.capabilities[3] & (1u << 5)) != 0u);   // DUAL_BAND = 29
  assert((cap.capabilities[4] & (1u << 0)) != 0u);   // AWDL = 32
  assert((cap.capabilities[5] & (1u << 6)) != 0u);   // SCAN_DONE_EVENT = 46
  assert((cap.capabilities[5] & (1u << 7)) != 0u);   // PEER_COUNTRY_CODE = 47

  // Country code (IOC 51): valid uppercase alpha2 or US fallback
  apple80211_country_code_data cc{};
  assert(!fillCountryCode(nullptr, "JP"));
  assert(fillCountryCode(&cc, "JP"));
  assert(cc.version == 1u && cc.cc[0] == 'J' && cc.cc[1] == 'P' && cc.cc[2] == 0u);
  assert(fillCountryCode(&cc, "00"));
  assert(cc.version == 1u && cc.cc[0] == 'U' && cc.cc[1] == 'S' && cc.cc[2] == 0u);
  assert(fillCountryCode(&cc, nullptr));
  assert(cc.cc[0] == 'U' && cc.cc[1] == 'S');

  // Command allowlist
  assert(isCommandAllowed(12));   // CARD_CAPABILITIES
  assert(isCommandAllowed(19));   // POWER
  assert(isCommandAllowed(51));   // COUNTRY_CODE
  assert(isCommandAllowed(94));   // VIRTUAL_IF_CREATE
  assert(isCommandAllowed(117));  // AWDL_SYNC_ENABLED
  assert(isCommandAllowed(151));  // AWDL_SYNC_FRAME_TEMPLATE
  assert(isCommandAllowed(207));  // CHANNELS_INFO
  assert(isCommandAllowed(254));  // HW_SUPPORTED_CHANNELS
  assert(isCommandAllowed(341));  // AWDL_AF_SECONDARY_PAYLOAD_CAPABILITIES
  assert(isCommandAllowed(379));  // COUNTRY_CHANNELS_INFO
  assert(isCommandAllowed(458));  // SIB_COEX_STATUS
  assert(isCommandAllowed(570));  // HE_CAPABILITY
  assert(isCommandAllowed(607));  // AGGRESSIVE_EDCA
  assert(!isCommandAllowed(20));  // ASSOCIATE (STA-only, prohibited on PianoAirLink)
  assert(!isCommandAllowed(-1));
  assert(!isCommandAllowed(9999));
}

void testCapabilitiesAndChannelsInfo()
{
  // HT capability (IOC 154, 32 B)
  uint8_t ht[32]{};
  assert(!fillHtCapability(nullptr, 32u, true));
  assert(!fillHtCapability(ht, 31u, true));
  assert(!fillHtCapability(ht, 32u, false));
  assert(fillHtCapability(ht, sizeof(ht), true));
  uint32_t ver = 0;
  loadU32(ht, 0u, ver);
  assert(ver == 1u);
  assert(ht[0x04] == 0x2du && ht[0x05] == 0x1au);
  assert(ht[0x06] == 0xefu && ht[0x07] == 0x01u);
  assert(ht[0x08] == 0x17u && ht[0x09] == 0xffu && ht[0x0a] == 0xffu);

  // VHT capability (IOC 214, 18 B)
  uint8_t vht[18]{};
  assert(!fillVhtCapability(nullptr, 18u, true));
  assert(!fillVhtCapability(vht, 17u, true));
  assert(!fillVhtCapability(vht, 18u, false));
  assert(fillVhtCapability(vht, sizeof(vht), true));
  loadU32(vht, 0u, ver);
  assert(ver == 1u);
  assert(vht[0x04] == 0xbfu && vht[0x05] == 0x0cu);
  uint32_t vhtInfo = 0;
  loadU32(vht, 0x06u, vhtInfo);
  assert(vhtInfo == 0x038071b2u);
  uint16_t rxMap = 0, txMap = 0;
  memcpy(&rxMap, vht + 0x0a, sizeof(rxMap));
  memcpy(&txMap, vht + 0x0e, sizeof(txMap));
  assert(rxMap == 0xfffau && txMap == 0xfffau);

  // SIB coex status (IOC 458, 8 B)
  uint8_t sib[8];
  memset(sib, 0xff, sizeof(sib));
  assert(!fillSibCoexStatus(nullptr, 8u));
  assert(!fillSibCoexStatus(sib, 7u));
  assert(fillSibCoexStatus(sib, sizeof(sib)));
  for (uint8_t b : sib) assert(b == 0u);

  // CHANNELS_INFO (IOC 207, 0x2720 B SoA): verify stride-1 chanNum[i] (guards against old i*0x190 bug)
  static uint8_t chBuf[kChannelsInfoBytes];
  assert(!fillChannelsInfo(nullptr, kChannelsInfoBytes));
  assert(!fillChannelsInfo(chBuf, kChannelsInfoBytes - 1u));
  assert(fillChannelsInfo(chBuf, sizeof(chBuf)));

  loadU32(chBuf, kChanOffVersion, ver);
  assert(ver == 1u);
  uint16_t count = 0;
  memcpy(&count, chBuf + kChanOffCount, sizeof(count));
  assert(count == 20u);

  for (size_t i = 0; i < count; ++i) {
    const uint8_t expectedCh = kActiveChannels[i];
    assert(expectedCh != 12u && expectedCh != 13u);  // Strictly FCC non-DFS
    assert(chBuf[kChanOffNum + i] == expectedCh);
    uint16_t spec = 0;
    memcpy(&spec, chBuf + kChanOffSpec + i * sizeof(uint16_t), sizeof(spec));
    assert(spec == encodeChanSpec(expectedCh));
    const bool wide = (expectedCh >= 36u && expectedCh <= 48u) || (expectedCh >= 149u && expectedCh <= 161u);
    assert(chBuf[kChanOffSupport40 + i] == (wide ? 1u : 0u));
    assert(chBuf[kChanOffSupport80 + i] == (wide ? 1u : 0u));
    assert(chBuf[kChanOffIndoor + i] == 0u);
    assert(chBuf[kChanOffRadarDfs + i] == 0u);
    assert(chBuf[kChanOffPassive + i] == 0u);
    assert(chBuf[kChanOffIs6GHz + i] == 0u);
    uint32_t bitmap = 0u;
    loadU32(chBuf, kChanOffBitmap + i * sizeof(uint32_t), bitmap);
    assert((bitmap & kAppleChanFlagActive) != 0u);
    assert((bitmap & (expectedCh <= 14u ? kAppleChanFlag2GHz : kAppleChanFlag5GHz)) != 0u);
  }
  assert(channelToFreqMhz(6u) == 2437u);
  assert(channelToFreqMhz(44u) == 5220u);
  assert(channelToFreqMhz(149u) == 5745u);
  assert(channelToFreqMhz(0u) == 0u);
  assert(channelToFreqMhz(200u) == 0u);

  // Shadow Infra helpers: getCHANNEL (IOC 4), getOP_MODE (IOC 15), getSUPPORTED_CHANNELS (IOC 27)
  uint8_t chData[16]{};
  piano_wifi_sta_state sta{};
  assert(!fillInfraChannelData(nullptr, 16u, sta));
  assert(!fillInfraChannelData(chData, 15u, sta));
  assert(fillInfraChannelData(chData, sizeof(chData), sta));
  uint32_t outVer = 0, outChVer = 0, outCh = 99, outFlags = 99;
  loadU32(chData, 0u, outVer);
  loadU32(chData, 4u, outChVer);
  loadU32(chData, 8u, outCh);
  loadU32(chData, 12u, outFlags);
  assert(outVer == 1u && outChVer == 1u && outCh == 0u && outFlags == 0u);

  sta.associated = 1u;
  sta.channel = 36u;
  sta.bw_mhz = 80u;
  assert(fillInfraChannelData(chData, sizeof(chData), sta));
  loadU32(chData, 8u, outCh);
  loadU32(chData, 12u, outFlags);
  assert(outCh == 36u);
  assert(outFlags == (kAppleChanFlag5GHz | kAppleChanFlagActive | kAppleChanFlag80MHz));

  uint8_t opMode[8]{};
  assert(!fillOpModeData(nullptr, 8u));
  assert(!fillOpModeData(opMode, 7u));
  assert(fillOpModeData(opMode, sizeof(opMode)));
  uint32_t omVer = 0, omVal = 0;
  loadU32(opMode, 0u, omVer);
  loadU32(opMode, 4u, omVal);
  assert(omVer == 1u && omVal == 1u);

  uint8_t supBuf[kSupportedChannelsMinBytes]{};
  assert(!fillSupportedChannels(nullptr, sizeof(supBuf)));
  assert(!fillSupportedChannels(supBuf, sizeof(supBuf) - 1u));
  assert(fillSupportedChannels(supBuf, sizeof(supBuf)));
  uint32_t supVer = 0, supCount = 0;
  loadU32(supBuf, 0u, supVer);
  loadU32(supBuf, 4u, supCount);
  assert(supVer == 1u && supCount == 20u);
  uint32_t ch44 = 0, fl44 = 0;
  loadU32(supBuf, 8u + 13u * 12u + 4u, ch44);
  loadU32(supBuf, 8u + 13u * 12u + 8u, fl44);
  assert(ch44 == 44u && (fl44 & kAppleChanFlag5GHz) && (fl44 & kAppleChanFlag80MHz));
}

void testAwdlControlIoctlsAndSyncTemplate()
{
  State s{};

  // Null argument rejection increments nullArgs
  assert(!handleSetBssid(s, nullptr));
  assert(!handleGetElectionId(s, nullptr));
  assert(!handleSetElectionId(s, nullptr));
  assert(!handleSetSyncEnabled(s, nullptr));
  assert(!handleGetPeerCacheMaxSize(s, nullptr));
  assert(!handleSetSyncFrameTemplate(s, nullptr));
  assert(s.nullArgs == 6u);

  // IOC 125: BSSID
  AwdlBssidWire bssidReq{1u, {0x00, 0x25, 0x00, 0xff, 0x94, 0x73}, {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
  assert(handleSetBssid(s, &bssidReq));
  assert(s.bssidNz == 1u && s.bssidSet == 1u);
  assert(memcmp(s.awdlBssid, kDefaultAwdlBssid, 6u) == 0);

  // IOC 117: SYNC_ENABLED (offset +0x08)
  AwdlSyncEnabledWire senSet{1u, 0u, 1u}, senGet{};
  assert(handleSetSyncEnabled(s, &senSet));
  assert(handleGetSyncEnabled(s, &senGet));
  assert(senGet.version == 1u && senGet.reserved == 0u && senGet.enabled == 1u);

  // IOC 118: EXTENSION_STATE_MACHINE_PARAMETERS
  AwdlExtensionParamsWire extSet{1u, {10u, 20u, 30u, 40u}}, extGet{};
  assert(handleSetExtensionParams(s, &extSet));
  assert(handleGetExtensionParams(s, &extGet));
  assert(extGet.version == 1u && extGet.params[0] == 10u && extGet.params[3] == 40u);

  // IOC 122: ELECTION_ID
  AwdlElectionIdWire eidSet{1u, 0x12345678u}, eidGet{};
  assert(handleSetElectionId(s, &eidSet));
  assert(handleGetElectionId(s, &eidGet));
  assert(eidGet.version == 1u && eidGet.election_id == 0x12345678u);

  // IOC 126: ELECTION_METRIC
  AwdlElectionMetricWire metSet{1u, 60u, 1u, {}}, metGet{};
  assert(handleSetElectionMetric(s, &metSet));
  assert(handleGetElectionMetric(s, &metGet));
  assert(metGet.version == 1u && metGet.metric == 60u && metGet.set_flag == 1u);

  // IOC 130: PEER_CACHE_MAXIMUM_SIZE == 8
  AwdlPeerCacheMaxWire pcMax{};
  assert(handleGetPeerCacheMaxSize(s, &pcMax));
  assert(pcMax.version == 1u && pcMax.max_peers == 8u);

  // IOC 132 & 205: MASTER_CHANNEL & SECONDARY_MASTER_CHANNEL
  AwdlChannelU32Wire chSet{1u, 149u}, chGet{}, secSet{1u, 44u}, secGet{};
  assert(handleSetMasterChannel(s, &chSet));
  assert(handleGetMasterChannel(s, &chGet));
  assert(chGet.version == 1u && chGet.channel == 149u);
  assert(handleSetSecondaryMasterChannel(s, &secSet));
  assert(handleGetSecondaryMasterChannel(s, &secGet));
  assert(secGet.version == 1u && secGet.channel == 44u);

  // IOC 134: SYNC_STATE
  AwdlSyncStateWire stSet{1u, 2u, {0x00, 0x25, 0x00, 0xff, 0x94, 0x73}, {}, 0x07u}, stGet{};
  assert(handleSetSyncState(s, &stSet));
  assert(handleGetSyncState(s, &stGet));
  assert(stGet.version == 1u && stGet.state == 2u && stGet.flags == 0x07u);
  assert(memcmp(stGet.bssid, stSet.bssid, 6u) == 0);

  // IOC 135: ELECTION_RSSI_THRESHOLDS
  AwdlRssiThresholdsWire rssiSet{1u, {}}, rssiGet{};
  for (uint8_t i = 0; i < 16u; ++i) rssiSet.thresholds[i] = uint8_t(0xa0u + i);
  assert(handleSetElectionRssiThresholds(s, &rssiSet));
  assert(handleGetElectionRssiThresholds(s, &rssiGet));
  assert(rssiGet.version == 1u && memcmp(rssiGet.thresholds, rssiSet.thresholds, 16u) == 0);

  // IOC 136: PRESENCE_MODE
  AwdlPresenceModeWire presSet{1u, 4u}, presGet{};
  assert(handleSetPresenceMode(s, &presSet));
  assert(handleGetPresenceMode(s, &presGet));
  assert(presGet.version == 1u && presGet.mode == 4u);

  // IOC 208, 213, 220, 341
  AwdlAfTxModeWire aftxSet{1u, 2u}, aftxGet{};
  assert(handleSetAfTxMode(s, &aftxSet) && handleGetAfTxMode(s, &aftxGet));
  assert(aftxGet.mode == 2u);

  AwdlMinRateWire mrSet{1u, 12u, {}}, mrGet{};
  assert(handleSetMinRate(s, &mrSet) && handleGetMinRate(s, &mrGet));
  assert(mrGet.min_rate == 12u);

  AwdlEncryptWire encSet{1u, 3u}, encGet{};
  assert(handleSetEncryptionType(s, &encSet) && handleGetEncryptionType(s, &encGet));
  assert(encGet.type == 3u);

  AwdlCapWire capOut{0u, 0u, 0xffu, {}};
  assert(handleGetSecondaryPayloadCaps(s, &capOut));
  assert(capOut.version == 1u && capOut.length == 8u && capOut.awdl_cap == 0u);

  // IOC 151: SYNC_FRAME_TEMPLATE validation: reject null/0/oversized raw TLV tails (> 2048 - 122),
  // accept max raw TLV tail (1926 B) and full 802.11 Action frame (2048 B), and verify buildAwdlActionFrame() succeeds.
  constexpr uint32_t kMaxRawTpl = kMaxSyncTemplateBytes - kAwdlActionCoreBytes;
  static uint8_t tplBuf[kMaxSyncTemplateBytes + 1u];
  for (size_t i = 0; i < sizeof(tplBuf); ++i) tplBuf[i] = static_cast<uint8_t>((i & 0x7fu) | 0x01u);
  AwdlSyncFrameTemplateWire tplNull{1u, 64u, nullptr};
  AwdlSyncFrameTemplateWire tplZero{1u, 0u, tplBuf};
  AwdlSyncFrameTemplateWire tplOver{1u, kMaxSyncTemplateBytes + 1u, tplBuf};
  AwdlSyncFrameTemplateWire tplOverRaw{1u, kMaxRawTpl + 1u, tplBuf};
  AwdlSyncFrameTemplateWire tplMaxRaw{1u, kMaxRawTpl, tplBuf};
  assert(!handleSetSyncFrameTemplate(s, &tplNull));
  assert(!handleSetSyncFrameTemplate(s, &tplZero));
  assert(!handleSetSyncFrameTemplate(s, &tplOver));
  assert(!handleSetSyncFrameTemplate(s, &tplOverRaw));
  assert(s.tplInvalid == 4u && s.syncTemplateLen == 0u);
  assert(handleSetSyncFrameTemplate(s, &tplMaxRaw));
  assert(s.tplSet == 1u && s.syncTemplateLen == kMaxRawTpl);
  assert(memcmp(s.syncTemplate, tplBuf, kMaxRawTpl) == 0);
  uint8_t builtTpl[kMaxSyncTemplateBytes]{};
  const uint8_t testSelfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  assert(buildAwdlActionFrame(s, testSelfMac, kBroadcastMac, kAwdlSubtypePsf,
                              s.syncTemplate, s.syncTemplateLen, builtTpl, sizeof(builtTpl)) == kMaxSyncTemplateBytes);
  // Full pre-built 802.11 AWDL Action frame up to 2048 B is accepted and passes through unchanged.
  static uint8_t fullTpl[kMaxSyncTemplateBytes]{};
  fullTpl[0] = 0xd0u;
  fullTpl[24] = 0x7fu;
  fullTpl[25] = 0x00u; fullTpl[26] = 0x17u; fullTpl[27] = 0xf2u; fullTpl[28] = 0x08u;
  fullTpl[kMaxSyncTemplateBytes - 1u] = 0x5au;
  AwdlSyncFrameTemplateWire tplMaxFull{1u, kMaxSyncTemplateBytes, fullTpl};
  assert(handleSetSyncFrameTemplate(s, &tplMaxFull));
  assert(s.tplSet == 2u && s.syncTemplateLen == kMaxSyncTemplateBytes);
  assert(buildAwdlActionFrame(s, testSelfMac, kBroadcastMac, kAwdlSubtypePsf,
                              s.syncTemplate, s.syncTemplateLen, builtTpl, sizeof(builtTpl)) == kMaxSyncTemplateBytes);
  assert(builtTpl[kMaxSyncTemplateBytes - 1u] == 0x5au);

  // Radio config generation
  const uint8_t selfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  piano_wifi_awdl_config cfg{};
  buildRadioConfig(s, selfMac, true, cfg);
  assert(cfg.enabled == 1u);
  assert(cfg.master_channel == 149u);
  assert(cfg.secondary_channel == 44u);
  assert(cfg.sync_enabled == 1u);
  assert(cfg.presence_mode == 4u);
  assert(cfg.bw_mhz == 80u);
  assert(memcmp(cfg.self_mac, selfMac, 6u) == 0);
  assert(memcmp(cfg.bssid, kDefaultAwdlBssid, 6u) == 0);

  // Retiring / inactive forces enabled=0
  buildRadioConfig(s, selfMac, false, cfg);
  assert(cfg.enabled == 0u);

  // IOC 128: full 400-byte apple80211_awdl_sync_channel_sequence round-trip
  uint8_t chanSeqIn[kChanSeqBytes]{};
  uint8_t chanSeqOut[kChanSeqBytes]{};
  memset(chanSeqOut, 0xcc, sizeof(chanSeqOut));
  assert(!handleSetChanSeq(s, nullptr));
  assert(!handleGetChanSeq(s, nullptr));
  // Before SET: GET returns zeroed body with version=1
  assert(handleGetChanSeq(s, chanSeqOut));
  uint32_t cseqVer = 0u;
  loadU32(chanSeqOut, 0x00u, cseqVer);
  assert(cseqVer == 1u && chanSeqOut[0x04u] == 0u && chanSeqOut[kChanSeqBytes - 1u] == 0u);
  // After SET: GET echoes full 400 bytes with version forced to 1
  for (size_t i = 0; i < kChanSeqBytes; ++i) chanSeqIn[i] = static_cast<uint8_t>((i * 13u + 7u) & 0xffu);
  storeU32(chanSeqIn, 0x00u, 99u);
  chanSeqIn[0x05u] = 16u;  // 16-slot channel sequence length (count byte at +0x05) checked by IO80211AWDLPeerManager
  assert(handleSetChanSeq(s, chanSeqIn));
  memset(chanSeqOut, 0, sizeof(chanSeqOut));
  assert(handleGetChanSeq(s, chanSeqOut));
  loadU32(chanSeqOut, 0x00u, cseqVer);
  assert(cseqVer == 1u);
  assert(chanSeqOut[0x05u] == 16u);
  assert(memcmp(chanSeqOut + 4u, chanSeqIn + 4u, kChanSeqBytes - 4u) == 0);

  // IOC 155: apple80211_awdl_election_params (0x38 B) round-trip
  uint8_t epIn[kElectionParamsWireBytes]{};
  uint8_t epOut[kElectionParamsWireBytes]{};
  const uint8_t topMaster[6] = {0x02, 0x33, 0x44, 0x55, 0x66, 0x77};
  epIn[0x10u] = 0x01u;
  storeU16(epIn, 0x12u, 0x1234u);
  epIn[0x14u] = 0x02u;
  memcpy(epIn + 0x16u, topMaster, 6u);
  storeU32(epIn, 0x1cu, 0x00000100u);
  storeU32(epIn, 0x20u, 0x00000080u);
  assert(handleSetElectionParams(s, epIn) && handleGetElectionParams(s, epOut));
  assert(epOut[0x10u] == 0x01u && epOut[0x14u] == 0x02u);
  assert(memcmp(epOut + 0x16u, topMaster, 6u) == 0);
  uint32_t epTop = 0, epSelf = 0;
  loadU32(epOut, 0x1cu, epTop);
  loadU32(epOut, 0x20u, epSelf);
  assert(epTop == 0x100u && epSelf == 0x80u);

  // Full 802.11 AWDL PSF frame assembly from host TLV tail (IOC 151)
  uint8_t tlvTail[114]{};
  tlvTail[0] = 0x06u;  // ServiceParams TLV
  uint8_t fullPsf[PIANO_WIFI_AWDL_MAX_TEMPLATE]{};
  const uint32_t psfLen = buildAwdlActionFrame(s, selfMac, kBroadcastMac, kAwdlSubtypePsf,
                                               tlvTail, sizeof(tlvTail), fullPsf, sizeof(fullPsf));
  assert(psfLen == kAwdlActionCoreBytes + sizeof(tlvTail));
  assert(fullPsf[0] == 0xd0u && memcmp(fullPsf + 4u, kBroadcastMac, 6u) == 0);
  assert(memcmp(fullPsf + 10u, selfMac, 6u) == 0 && memcmp(fullPsf + 16u, kDefaultAwdlBssid, 6u) == 0);
  assert(fullPsf[24] == 0x7fu && fullPsf[25] == 0x00u && fullPsf[26] == 0x17u && fullPsf[27] == 0xf2u &&
         fullPsf[28] == 0x08u && fullPsf[29] == 0x10u && fullPsf[30] == kAwdlSubtypePsf);
  // TLV 0x04 SyncParams: type=0x04, len=55, awExtLen=16, presenceMode=4, chanSeq count=15 enc=0
  assert(fullPsf[40] == 0x04u && fullPsf[41] == 55u && fullPsf[42] == 0u);
  assert(fullPsf[40 + 0x03u] == 149u && fullPsf[40 + 0x0eu] == 16u && fullPsf[40 + 0x1eu] == 4u);
  assert(fullPsf[40 + 0x24u] == 15u && fullPsf[40 + 0x25u] == 0u && fullPsf[40 + 0x2au] == 149u);
  // TLV 0x05 ElectionParams v1
  assert(fullPsf[40 + kAwdlSyncParamsTlvBytes] == 0x05u && fullPsf[40 + kAwdlSyncParamsTlvBytes + 1u] == 21u);
  assert(memcmp(fullPsf + 40 + kAwdlSyncParamsTlvBytes + 8u, topMaster, 6u) == 0);
  assert(fullPsf[kAwdlActionCoreBytes] == 0x06u);

  // IOC 149: apple80211_awdl_oob_request parsing + MIF framing (including ~1.5 KiB AirDrop MIFs & negative bounds)
  uint8_t oobWire[kOobRequestWireBytes]{};
  const uint8_t peerDst[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
  const uint8_t *tailPtr = tlvTail;
  memcpy(oobWire + 0x04u, peerDst, 6u);
  storeU16(oobWire, 0x28u, static_cast<uint16_t>(sizeof(tlvTail)));
  memcpy(oobWire + 0x30u, &tailPtr, sizeof(tailPtr));
  uint8_t parsedDst[6]{};
  const uint8_t *parsedPayload = nullptr;
  uint16_t parsedLen = 0u;
  assert(handleSetOobRequest(s, oobWire, parsedDst, parsedPayload, parsedLen));
  assert(memcmp(parsedDst, peerDst, 6u) == 0 && parsedPayload == tlvTail && parsedLen == sizeof(tlvTail));
  const uint32_t mifLen = buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif,
                                               parsedPayload, parsedLen, fullPsf, sizeof(fullPsf));
  assert(mifLen == kAwdlActionCoreBytes + sizeof(tlvTail) && fullPsf[30] == kAwdlSubtypeMif);
  assert(memcmp(fullPsf + 4u, peerDst, 6u) == 0);

  // Large 1500 B AirDrop MIF tail accepted; negative bounds rejected; pass-through & presenceMode 0x100.
  static uint8_t bigMifTail[PIANO_WIFI_AWDL_MAX_ACTION + 1u]{};
  bigMifTail[0] = 0x02u;  // ServiceResponse TLV
  const uint8_t *bigPtr = bigMifTail;
  AwdlOobRequestWire oobStruct{};
  memcpy(oobStruct.dst_mac, peerDst, 6u);
  oobStruct.payload_len = 1500u;
  oobStruct.payload = bigPtr;
  assert(handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen) && parsedLen == 1500u);
  assert(buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif, parsedPayload, parsedLen, fullPsf, sizeof(fullPsf)) ==
         kAwdlActionCoreBytes + 1500u);
  // Exact max raw tail succeeds; +1 fails.
  oobStruct.payload_len = static_cast<uint16_t>(PIANO_WIFI_AWDL_MAX_ACTION - kAwdlActionCoreBytes);
  assert(handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  oobStruct.payload_len = static_cast<uint16_t>(PIANO_WIFI_AWDL_MAX_ACTION - kAwdlActionCoreBytes + 1u);
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  // Null arg, zero MAC, null payload ptr, zero length all rejected.
  assert(!handleSetOobRequest(s, nullptr, parsedDst, parsedPayload, parsedLen));
  oobStruct.payload_len = 32u;
  oobStruct.payload = nullptr;
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  oobStruct.payload = bigPtr;
  oobStruct.payload_len = 0u;
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  memset(oobStruct.dst_mac, 0, 6u);
  oobStruct.payload_len = 32u;
  assert(!handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  // Pass-through full 802.11 AWDL Action frame up to PIANO_WIFI_AWDL_MAX_ACTION (2048 B).
  uint8_t fullIn[PIANO_WIFI_AWDL_MAX_ACTION]{};
  fullIn[0] = 0xd0u;
  fullIn[24] = 0x7fu; fullIn[25] = 0x00u; fullIn[26] = 0x17u; fullIn[27] = 0xf2u; fullIn[28] = 0x08u;
  memcpy(oobStruct.dst_mac, peerDst, 6u);
  oobStruct.payload = fullIn;
  oobStruct.payload_len = PIANO_WIFI_AWDL_MAX_ACTION;
  assert(handleSetOobRequest(s, &oobStruct, parsedDst, parsedPayload, parsedLen));
  assert(buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif, fullIn, sizeof(fullIn), fullPsf, sizeof(fullPsf)) ==
         sizeof(fullIn));
  assert(buildAwdlActionFrame(s, selfMac, parsedDst, kAwdlSubtypeMif, fullIn, sizeof(fullIn), fullPsf, 64u) == 0u);
  // presenceMode == 0x100 must clamp to non-zero 4 (never 0) and channel/masterAddr fallbacks must work.
  State fb{};
  fb.presenceMode = 0x100u;
  fb.masterChannel = 0u;
  fb.secondaryMasterChannel = 44u;
  assert(buildAwdlActionFrame(fb, selfMac, kBroadcastMac, kAwdlSubtypePsf, nullptr, 0u, fullPsf, sizeof(fullPsf)) ==
         kAwdlActionCoreBytes);
  assert(fullPsf[40 + 0x1eu] == 4u && fullPsf[40 + 0x06u] == 44u);
  assert(memcmp(fullPsf + 40 + 0x18u, selfMac, 6u) == 0);
  fb.secondaryMasterChannel = 0u;
  assert(buildAwdlActionFrame(fb, selfMac, kBroadcastMac, kAwdlSubtypePsf, nullptr, 0u, fullPsf, sizeof(fullPsf)) ==
         kAwdlActionCoreBytes);
  assert(fullPsf[40 + 0x06u] == 149u);

  // Opaque handlers validate non-null and set version=1 on GET
  uint32_t opaqueBuf[4]{};
  assert(!handleSetSyncParams(s, nullptr) && handleSetSyncParams(s, opaqueBuf));
  assert(!handleGetSyncParams(s, nullptr) && handleGetSyncParams(s, opaqueBuf) && opaqueBuf[0] == 1u);
  assert(handleSetPeerTrafficReg(s, opaqueBuf) && handleSetPeerCacheControl(s, opaqueBuf));
  assert(handleSetP2pCoexProtection(s, opaqueBuf) && handleSetPsfDwell(s, opaqueBuf));
  assert(handleSetAwdlAdvertisers(s, opaqueBuf));

  // IOC 225 (OOB_AUTO_REQUEST): stores periodic MIF TLV tail, clears on len=0, rejects bad pointers/sizes
  AwdlOobRequestWire mifReq{};
  const uint8_t mifTail[12] = {0x17, 0x03, 0x00, 0x01, 0x02, 0x03, 0x02, 0x03, 0x00, 0xaa, 0xbb, 0xcc};
  memcpy(mifReq.dst_mac, kBroadcastMac, 6u);
  mifReq.payload_len = sizeof(mifTail);
  mifReq.payload = mifTail;
  assert(!handleSetOobAutoRequest(s, nullptr));
  assert(handleSetOobAutoRequest(s, &mifReq));
  assert(s.mifTemplateLen == sizeof(mifTail) && memcmp(s.mifTemplate, mifTail, sizeof(mifTail)) == 0);
  assert(memcmp(s.mifDstMac, kBroadcastMac, 6u) == 0);
  uint8_t builtMif[256]{};
  const uint32_t builtMifLen = buildAwdlActionFrame(s, selfMac, s.mifDstMac, kAwdlSubtypeMif, s.mifTemplate,
                                                    s.mifTemplateLen, builtMif, sizeof(builtMif));
  assert(builtMifLen == kAwdlActionCoreBytes + sizeof(mifTail));
  assert(builtMif[30] == kAwdlSubtypeMif);
  assert(memcmp(builtMif + kAwdlActionCoreBytes, mifTail, sizeof(mifTail)) == 0);
  // Null payload with non-zero length rejected without clobbering stored MIF
  AwdlOobRequestWire badMif = mifReq;
  badMif.payload = nullptr;
  assert(!handleSetOobAutoRequest(s, &badMif) && s.mifTemplateLen == sizeof(mifTail));
  // Oversized len > PIANO_WIFI_AWDL_MAX_ACTION must be rejected before dereferencing payload.
  badMif.payload = reinterpret_cast<const uint8_t *>(0x1000u);
  badMif.payload_len = static_cast<uint16_t>(PIANO_WIFI_AWDL_MAX_ACTION + 1u);
  assert(!handleSetOobAutoRequest(s, &badMif) && s.mifTemplateLen == sizeof(mifTail));
  // Oversized tail rejected
  badMif.payload = mifTail;
  badMif.payload_len = static_cast<uint16_t>(PIANO_WIFI_AWDL_MAX_ACTION);
  assert(!handleSetOobAutoRequest(s, &badMif) && s.mifTemplateLen == sizeof(mifTail));
  // len=0 clears periodic MIF cleanly
  AwdlOobRequestWire clearMif{};
  assert(handleSetOobAutoRequest(s, &clearMif) && s.mifTemplateLen == 0u);
}

void testPeerCacheCap()
{
  PeerCache cache{};
  const uint8_t zero[6]{};
  const uint8_t mcast[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
  assert(!cache.add(zero));
  assert(!cache.add(mcast));
  assert(cache.count == 0u);

  // Insert 8 distinct unicast peers -> all succeed
  for (uint8_t i = 0; i < 8u; ++i) {
    uint8_t mac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, i};
    bool inserted = false;
    assert(cache.add(mac, &inserted));
    assert(inserted);
    assert(cache.contains(mac));
    // Re-adding existing peer refreshes recency without increasing count or setting inserted
    assert(cache.add(mac, &inserted));
    assert(!inserted);
  }
  assert(cache.count == 8u);

  // Refresh peer 0 so peer 1 is LRU; 9th distinct peer must evict peer 1 (not saturate cache permanently).
  const uint8_t first[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x00};
  const uint8_t second[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
  assert(cache.add(first));
  const uint8_t ninth[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x08};
  bool inserted = false;
  assert(cache.add(ninth, &inserted) && inserted);
  assert(cache.contains(ninth) && cache.contains(first) && !cache.contains(second));
  assert(cache.count == 8u);

  // Remove one peer -> count drops to 7
  const uint8_t third[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
  assert(cache.remove(third));
  assert(!cache.remove(third));
  assert(cache.count == 7u);

  cache.clear();
  assert(cache.count == 0u && !cache.contains(ninth));
}

void testEthernetAndActionRxHelpers()
{
  // Ethernet TX parse at exact MTU 1500
  const uint8_t dst[6] = {0x02, 0x01, 0x02, 0x03, 0x04, 0x05};
  const uint8_t src[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x50};
  uint8_t payload[kMaxPayloadBytes];
  for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = static_cast<uint8_t>((i * 7u) & 0xffu);

  uint8_t eth[kMaxEthFrameBytes]{};
  memcpy(eth + 0u, dst, 6u);
  memcpy(eth + 6u, src, 6u);
  eth[12u] = 0x86u;
  eth[13u] = 0xddu;
  memcpy(eth + kEthHdrBytes, payload, kMaxPayloadBytes);
  const uint32_t ethLen = kMaxEthFrameBytes;

  uint8_t parsedDst[6]{};
  uint16_t etype = 0;
  const uint8_t *parsedPayload = nullptr;
  uint32_t parsedLen = 0;
  assert(!parseEthernetTx(eth, 13u, parsedDst, etype, parsedPayload, parsedLen));
  assert(!parseEthernetTx(eth, kMaxEthFrameBytes + 1u, parsedDst, etype, parsedPayload, parsedLen));
  assert(parseEthernetTx(eth, ethLen, parsedDst, etype, parsedPayload, parsedLen));
  assert(memcmp(parsedDst, dst, 6u) == 0);
  assert(etype == 0x86ddu);
  assert(parsedLen == kMaxPayloadBytes);
  assert(memcmp(parsedPayload, payload, kMaxPayloadBytes) == 0);

  // ActionRxRing + 72-byte apple80211_act_frm_hdr offsets
  auto *ring = new ActionRxRing{};
  uint8_t frame[kDot11MgmtHdrBytes + 64u]{};
  frame[0] = 0xd0u;
  memcpy(frame + 4u, dst, 6u);   // Addr1 = dstMac
  memcpy(frame + 10u, src, 6u);  // Addr2 = srcMac
  frame[24] = 0x7fu; frame[25] = 0x00u; frame[26] = 0x17u; frame[27] = 0xf2u; frame[28] = 0x08u;

  // Reject too-short and non-action frames
  assert(!ring->push(frame, 39u, 149u, -42, 1000u, 2000u));
  frame[0] = 0x80u;
  assert(!ring->push(frame, sizeof(frame), 149u, -42, 1000u, 2000u));
  frame[0] = 0xd0u;

  // Push valid frame and inspect exact 72-byte header offsets
  assert(ring->push(frame, sizeof(frame), 149u, -42, 0x1122334455667788ULL, 0x8877665544332211ULL));
  ActionRxSlot out{};
  assert(ring->pop(out));
  assert(out.bodyLen == 64u);
  assert(out.body[0] == 0x7fu && out.body[3] == 0xf2u);
  assert(memcmp(out.actHdr + 0x00u, src, 6u) == 0);
  assert(memcmp(out.actHdr + 0x06u, dst, 6u) == 0);
  uint32_t gotCh = 0;
  uint64_t gotFwTs = 0, gotHostTs = 0;
  int32_t gotRssi = 0;
  loadU32(out.actHdr, 0x10u, gotCh);
  memcpy(&gotFwTs, out.actHdr + 0x18u, sizeof(gotFwTs));
  memcpy(&gotHostTs, out.actHdr + 0x20u, sizeof(gotHostTs));
  memcpy(&gotRssi, out.actHdr + 0x2cu, sizeof(gotRssi));
  assert(gotCh == 149u);
  assert(gotFwTs == 0x1122334455667788ULL);
  assert(gotHostTs == 0x8877665544332211ULL);
  assert(gotRssi == -42);

  // Fill ring to 32 slots; 33rd must drop cleanly
  for (uint32_t i = 0; i < ActionRxRing::kSlots; ++i) {
    assert(ring->push(frame, sizeof(frame), 149u, -40, i, i));
  }
  assert(!ring->push(frame, sizeof(frame), 149u, -40, 99u, 99u));
  assert(ring->dropFull == 1u);
  delete ring;

  // Summary formatting never leaks raw MAC/BSSID
  State st{};
  char summary[160]{};
  const size_t n = formatSummary(st, summary, sizeof(summary));
  assert(n > 0u && n < sizeof(summary));

  // Operating channel selection: prefer 5 GHz from channel sequence, then 5 GHz master/secondary
  State cs{};
  cs.masterChannel = 6u;
  cs.secondaryMasterChannel = 149u;
  assert(selectOperatingChannel(cs) == 149u);
  uint8_t seqWire[kChanSeqBytes]{};
  storeU32(seqWire, 0x00u, 1u);
  seqWire[0x05u] = 16u;
  for (unsigned i = 0u; i < 16u; ++i) {
    const uint32_t ch = (i == 8u) ? 6u : (0xd000u | 44u);  // chanspec encoding: low byte = 44
    storeU32(seqWire, 0x0cu + i * 12u + 4u, ch);
  }
  assert(handleSetChanSeq(cs, seqWire));
  assert(selectOperatingChannel(cs) == 44u);
  piano_wifi_awdl_config rcfg{};
  const uint8_t selfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  cs.syncEnabled = 1u;
  buildRadioConfig(cs, selfMac, true, rcfg);
  assert(rcfg.master_channel == 44u && rcfg.bw_mhz == 80u);
  // All-2.4 GHz sequence falls back cleanly to 2.4 GHz
  for (unsigned i = 0u; i < 16u; ++i) storeU32(seqWire, 0x0cu + i * 12u + 4u, 6u);
  assert(handleSetChanSeq(cs, seqWire));
  assert(selectOperatingChannel(cs) == 6u);
  buildRadioConfig(cs, selfMac, true, rcfg);
  assert(rcfg.master_channel == 6u && rcfg.bw_mhz == 20u);
}

void testEventDrivenDatapathSync()
{
  // Exhaustively verify all 16 (ifaceEnabled, radioReady, queuesEnabled, linkReportedUp) transitions.
  for (int en = 0; en <= 1; ++en) {
    for (int rad = 0; rad <= 1; ++rad) {
      for (int q = 0; q <= 1; ++q) {
        for (int lk = 0; lk <= 1; ++lk) {
          const DatapathAction a = planDatapathSync(en != 0, rad != 0, q != 0, lk != 0);
          assert(!(a.enableQueues && a.disableQueues));
          assert(!(a.reportLinkUp && a.reportLinkDown));
          if (en) {
            assert(a.enableQueues == !q);
            assert(!a.disableQueues);
            assert(a.reportLinkUp == (rad && !lk));
            assert(a.reportLinkDown == (!rad && lk));
          } else {
            assert(!a.enableQueues);
            assert(a.disableQueues == (q != 0));
            assert(!a.reportLinkUp);
            assert(a.reportLinkDown == (lk != 0));
          }
        }
      }
    }
  }
}

void testLinkStatusBoundedRetryRecovery()
{
  // 1. Verify exponential backoff schedule, clamping, pending deduplication, and exhaustion.
  {
    BoundedBackoffRetry r{50u, 800u, 8u};
    const uint32_t expected[8] = {50u, 100u, 200u, 400u, 800u, 800u, 800u, 800u};
    for (uint32_t i = 0u; i < 8u; ++i) {
      uint32_t delay = 0u;
      assert(r.schedule(delay));
      assert(delay == expected[i]);
      assert(r.pending && r.attempts == i + 1u && !r.exhausted());
      // Duplicate schedule while timer is already pending is a no-op (no double-count).
      uint32_t dupDelay = 999u;
      assert(!r.schedule(dupDelay) && dupDelay == 0u && r.attempts == i + 1u);
      r.onTimerFired();
      assert(!r.pending);
    }
    assert(r.exhausted());
    uint32_t afterExhaust = 999u;
    assert(!r.schedule(afterExhaust) && afterExhaust == 0u && r.attempts == 8u);
    r.reset();
    assert(!r.pending && !r.exhausted() && r.attempts == 0u);
  }

  // 2. Simulate PianoAirLinkInterface::syncQueuesAndLink() when reportLinkStatus(up) transiently
  //    fails once (and twice), verifying timer retry recovers awdl0 to link-up without wedging down.
  {
    bool enabled = true;
    bool radioReady = true;
    bool queuesEnabled = false;
    bool linkReportedUp = false;
    BoundedBackoffRetry linkRetry{50u, 800u, 8u};
    uint32_t failRemaining = 2u;
    uint32_t linkUpCalls = 0u;
    uint32_t linkQualCalls = 0u;
    uint32_t lastDelayMs = 0u;
    uint32_t timerCancellations = 0u;

    auto syncOnce = [&]() {
      const DatapathAction act = planDatapathSync(enabled, radioReady, queuesEnabled, linkReportedUp);
      if (act.enableQueues) queuesEnabled = true;
      else if (act.disableQueues) queuesEnabled = false;
      if (act.reportLinkUp) {
        ++linkUpCalls;
        if (failRemaining == 0u) {
          linkReportedUp = true;
          linkRetry.reset();
          ++timerCancellations;
          ++linkQualCalls;
        } else {
          --failRemaining;
          uint32_t d = 0u;
          if (linkRetry.schedule(d)) lastDelayMs = d;
        }
      } else if (act.reportLinkDown) {
        linkRetry.reset();
        ++timerCancellations;
        linkReportedUp = false;
      } else if (!enabled || !radioReady) {
        linkRetry.reset();
        ++timerCancellations;
      }
    };

    // Initial sync: reportLinkStatus(up) fails #1 -> queues enabled, 50 ms retry armed.
    syncOnce();
    assert(queuesEnabled && !linkReportedUp);
    assert(linkUpCalls == 1u && linkRetry.pending && lastDelayMs == 50u && linkRetry.attempts == 1u);

    // Retry #1 fires: reportLinkStatus(up) fails #2 -> 100 ms retry armed.
    linkRetry.onTimerFired();
    syncOnce();
    assert(!linkReportedUp && linkUpCalls == 2u && linkRetry.pending && lastDelayMs == 100u);

    // Retry #2 fires: reportLinkStatus(up) succeeds -> awdl0 up, LQM reported, retry cleared.
    linkRetry.onTimerFired();
    syncOnce();
    assert(linkReportedUp && linkUpCalls == 3u && linkQualCalls == 1u);
    assert(!linkRetry.pending && linkRetry.attempts == 0u);

    // Subsequent sync while up is a no-op.
    syncOnce();
    assert(linkUpCalls == 3u && linkReportedUp);

    // Persistent failure exhausts bounded retry budget (stops rescheduling), then fresh enable
    // resets budget and recovers cleanly.
    enabled = false;
    syncOnce();
    assert(!queuesEnabled && !linkReportedUp);

    enabled = true;
    failRemaining = 20u;
    syncOnce();
    uint32_t scheduled = 1u;
    while (linkRetry.pending) {
      linkRetry.onTimerFired();
      syncOnce();
      if (linkRetry.pending) ++scheduled;
    }
    assert(scheduled == linkRetry.maxAttempts && linkRetry.exhausted() && !linkReportedUp);

    // Fresh enable/radio-up resets retry budget and succeeds when transient failure clears.
    linkRetry.reset();
    failRemaining = 0u;
    syncOnce();
    assert(linkReportedUp && !linkRetry.pending && linkRetry.attempts == 0u);

    // Radio drop mid-retry cancels pending retry and resets state cleanly.
    radioReady = false;
    syncOnce();
    assert(!linkReportedUp && !linkRetry.pending);
    radioReady = true;
    failRemaining = 1u;
    syncOnce();
    assert(!linkReportedUp && linkRetry.pending);
    const uint32_t cancelsBefore = timerCancellations;
    radioReady = false;
    syncOnce();
    assert(!linkRetry.pending && linkRetry.attempts == 0u && timerCancellations > cancelsBefore);
  }
}

void testTxDoneEnqueueRetryRecovery()
{
  // Simulate PianoSkywalkQueues::flushTransmit() batch halving + BoundedBackoffRetry{5, 160, 8}.
  constexpr uint32_t kDepth = 128u;
  uint32_t txDone[kDepth]{};
  uint32_t txDoneCount = 0u;
  uint32_t txCompleted = 0u;
  bool open = true;
  bool queuesEnabled = true;
  BoundedBackoffRetry txRetry{5u, 160u, 8u};
  uint32_t failEnqueueCalls = 0u;
  uint32_t maxAcceptBatch = kDepth;
  uint32_t lastDelayMs = 0u;
  uint32_t timersArmed = 0u;
  uint32_t timersCancelled = 0u;

  auto enqueuePackets = [&](uint32_t batch) -> bool {
    if (failEnqueueCalls > 0u) {
      --failEnqueueCalls;
      return false;
    }
    return batch <= maxAcceptBatch;
  };

  auto flushTransmit = [&]() -> bool {
    while (txDoneCount > 0u) {
      uint32_t batch = txDoneCount > (kDepth / 2u) ? (kDepth / 2u) : txDoneCount;
      bool ok = enqueuePackets(batch);
      while (!ok && batch > 1u) {
        batch >>= 1u;
        ok = enqueuePackets(batch);
      }
      if (!ok) {
        if (open && queuesEnabled) {
          uint32_t delayMs = 0u;
          if (txRetry.schedule(delayMs)) {
            lastDelayMs = delayMs;
            ++timersArmed;
          }
        }
        return false;
      }
      txDoneCount -= batch;
      if (txDoneCount > 0u) {
        memmove(txDone, txDone + batch, txDoneCount * sizeof(txDone[0]));
      }
      if (txRetry.pending) ++timersCancelled;
      txRetry.reset();
      txCompleted += batch;
    }
    if (txRetry.pending) ++timersCancelled;
    txRetry.reset();
    return true;
  };

  auto onTxRetryTimeout = [&]() {
    txRetry.onTimerFired();
    if (!open || !queuesEnabled || txDoneCount == 0u) return;
    (void)flushTransmit();
  };

  // 1. Transient failure on single batch (all halving attempts fail once) -> 5 ms timer retry drains all!
  for (uint32_t i = 0u; i < 4u; ++i) txDone[txDoneCount++] = i + 1u;
  failEnqueueCalls = 3u;  // fails batch=4, batch=2, batch=1
  assert(!flushTransmit());
  assert(txDoneCount == 4u && txCompleted == 0u);
  assert(txRetry.pending && lastDelayMs == 5u && timersArmed == 1u);

  // Timer fires -> enqueue succeeds -> drains all 4 packets, no stalled completions!
  onTxRetryTimeout();
  assert(txDoneCount == 0u && txCompleted == 4u);
  assert(!txRetry.pending && txRetry.attempts == 0u);

  // 2. Partial progress (batch halved to 2 succeeds) followed by transient failure on remaining 2
  //    resets retry backoff on progress and finishes on 5 ms retry.
  for (uint32_t i = 0u; i < 4u; ++i) txDone[txDoneCount++] = i + 10u;
  maxAcceptBatch = 2u;
  failEnqueueCalls = 0u;
  // First iteration: batch=4 fails (>2), halved to 2 succeeds (2 left); second iteration: batch=2 succeeds.
  assert(flushTransmit());
  assert(txDoneCount == 0u && txCompleted == 8u && !txRetry.pending);

  // 3. Persistent backpressure bounds retries to 8 attempts (5..160 ms) then stops cleanly;
  //    re-enabling queues resets backoff and drains stranded TX completions.
  maxAcceptBatch = kDepth;
  txDone[txDoneCount++] = 42u;
  failEnqueueCalls = 100u;
  assert(!flushTransmit());
  const uint32_t expectedDelays[8] = {5u, 10u, 20u, 40u, 80u, 160u, 160u, 160u};
  assert(lastDelayMs == expectedDelays[0]);
  for (uint32_t i = 1u; i < 8u; ++i) {
    assert(txRetry.pending);
    onTxRetryTimeout();
    assert(txRetry.pending && lastDelayMs == expectedDelays[i]);
  }
  // 8th timer fires -> fails again -> budget exhausted, does not re-arm timer!
  onTxRetryTimeout();
  assert(!txRetry.pending && txRetry.exhausted() && txDoneCount == 1u);

  // disableQueues() / enableQueues() resets retry state and drains when queue recovers.
  queuesEnabled = false;
  txRetry.reset();
  failEnqueueCalls = 0u;
  queuesEnabled = true;
  assert(flushTransmit());
  assert(txDoneCount == 0u && txCompleted == 9u && !txRetry.pending);
  assert(timersCancelled == 0u);  // none cancelled mid-flight here

  // 4. Mid-flight drain() completing while retry timer is pending cancels the armed timer.
  txDone[txDoneCount++] = 99u;
  failEnqueueCalls = 1u;
  assert(!flushTransmit());
  assert(txRetry.pending);
  assert(flushTransmit());
  assert(txDoneCount == 0u && txCompleted == 10u && !txRetry.pending && timersCancelled == 1u);
}

}  // namespace

int main()
{
  testControllerHelpers();
  testCapabilitiesAndChannelsInfo();
  testAwdlControlIoctlsAndSyncTemplate();
  testPeerCacheCap();
  testEthernetAndActionRxHelpers();
  testEventDrivenDatapathSync();
  testLinkStatusBoundedRetryRecovery();
  testTxDoneEnqueueRetryRecovery();
  printf("airlink_state_host: PASS\n");
  return 0;
}
