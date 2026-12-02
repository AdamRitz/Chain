#ifndef CHAIN_MESSAGE_H
#define CHAIN_MESSAGE_H
#include <span>
#include "../Network/VdfPeerProtocol.h"
#include "../Network/WorkTicketRelay.h"
#include "../DB/DB.h"
#include "../Time/Time.h"
using namespace std;

constexpr size_t maxMessageSize=maxBlockBytes;
vector<uint8_t> GenerateMessage(uint8_t type,span<const uint8_t> payload) {
    if (payload.size()>maxMessageSize) throw invalid_argument("Message too large");
    vector<uint8_t> message(5+payload.size());
    message[0]=type;
    WriteU32(message.data()+1,uint32_t(payload.size()));
    if (!payload.empty()) memcpy(message.data()+5,payload.data(),payload.size());
    return message;
}
bool VerifyMessageSize(uint8_t type,uint32_t size) {
    if (size>maxMessageSize) return false;
    switch (type) {
        case 1:return size==176;
        case 2:case 7:case 22:return size>=112;
        case 4:case 8:case 13:return size==0;
        case 5:case 6:case 12:return size==8;
        case 9:return size%6==0&&size<=1024*6;
        case 10:return size>0&&size%176==0&&size<=maxProtocolTx*176;
        case 11:return size==16;
        case 14:return size<=16384;
        case 15:return size==32;
        case 16:return size==17;
        case 17:return size>=221&&size<=176+45+maxEvmInput;
        case 18:return size>=225;
        case 19:return size==0||size==1;
        case 20:return size==80||size==88;
        case 21:case 23:return size==32;
        case 24:case 26:return size<=maxBlockBytes;
        case 25:return size==20||size==52;
        case 27:case 29:return size==8;
        case 28:return size==24;
        case 30:case 32:case 34:case 36:case 38:return size<=16384;
        case 31:case 37:return size>0&&size%32==0&&size<=128*32;
        case 33:case 35:return size==0;
        case 39:return size>=112&&size<=112+maxProtocolTx*33+chain::vdf_consensus::kMaxEncodedBytes;
        case 40:return size>32&&(size-32)%4==0&&size<=32+maxProtocolTx*4;
        case 41:return size>=216;
        case 42:return size==10;
        case 43:return size>=118;
        case 44:return size>0&&size%176==0&&size<=maxProtocolTx*176;
        case 46:return size>0&&size<=16384;
        case 47:return size<=maxBlockBytes;
        case 48:return size<=1024*19;
        case 49:return size==chain::vdf_election::kEncodedBytes;
        case 50:return size==0;
        case 51:return size>=120&&size<=120+(maxProtocolTx+7)/8+maxProtocolTx*6+chain::vdf_consensus::kMaxEncodedBytes;
        case 52:return size>=128&&size<=8+120+(maxProtocolTx+7)/8+maxProtocolTx*6+chain::vdf_consensus::kMaxEncodedBytes+64*8+65536;
        case 53:case 54:return size>0&&size%33==0&&size<=1024*33;
        case 55:return size>17&&size<=17+65536;
        case 56:return size==chain::vdf_peer::kChallengeBytes;
        case 57:return size==chain::vdf_peer::kIdentityBytes;
        case 58:return size>0&&size%chain::vdf_peer::kHintBytes==0&&size<=chain::vdf_peer::kHintBytes*chain::vdf_peer::kMaxHints;
        case 60:case 61:return size==chain::work_election::kBeaconBytes;
        case 62: {
            const auto announcementBytes=chain::vdf_consensus::config.workElection&&
                chain::vdf_consensus::config.workElectionVersion==2?crypto_sign_BYTES:0;
            return size>=chain::work_election::kTicketHeaderBytes+crypto_sign_BYTES+
                chain::work_election::kWorkBytes+announcementBytes&&
                size<=chain::work_election::kMaxTicketBytes+announcementBytes;
        }
        case 63:return chain::work_relay::ValidSize(size,chain::work_relay::kInventoryLimit);
        case 64:return chain::work_relay::ValidSize(size,chain::work_relay::kRequestLimit);
        case 45:return size>0&&size<=maxProtocolTx;
        default:return false;
    }
}
vector<uint8_t> GenerateNewBlockMessage(const vector<uint8_t>& block) { return GenerateMessage(2,block); }
vector<uint8_t> GenerateHeightMessage(uint8_t type=12) {
    array<uint8_t,8> data;
    WriteU64(data.data(),DBReadBlockHeight());
    return GenerateMessage(type,data);
}
vector<uint8_t> GenerateBlockMessage(uint64_t height) {
    auto block=DBReadBlockByHeight(to_string(height));
    if (block.empty()) return {};
    return GenerateMessage(7,block);
}
vector<uint8_t> GenerateRequestDiscoveryMessage() { return GenerateMessage(8,{}); }
vector<uint8_t> GenerateTxTimeACKMessage(const vector<uint8_t>& T2) {
    if (T2.size()!=8) throw invalid_argument("Invalid timestamp");
    array<uint8_t,16> data;
    auto T3=GetTime();
    memcpy(data.data(),T2.data(),8);
    memcpy(data.data()+8,T3.data(),8);
    return GenerateMessage(11,data);
}
#endif
