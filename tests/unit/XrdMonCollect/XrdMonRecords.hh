#ifndef __XRDMON_TEST_RECORDS_HH__
#define __XRDMON_TEST_RECORDS_HH__
//------------------------------------------------------------------------------
// Builders of monitoring packets for the unit tests of xrdmoncollect. The
// packets have the on-the-wire layout (network byte order) of
// src/XrdXrootd/XrdXrootdMonData.hh.
//------------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

namespace XrdMonTest
{
// Big-endian byte builder.
struct W
{
   std::vector<unsigned char> b;
   void u8 (uint8_t v)  {b.push_back(v);}
   void u16(uint16_t v) {b.push_back(v >> 8); b.push_back(v & 0xff);}
   void u32(uint32_t v) {for (int i = 3; i >= 0; i--) b.push_back((v >> (8*i)) & 0xff);}
   void u64(uint64_t v) {for (int i = 7; i >= 0; i--) b.push_back((v >> (8*i)) & 0xff);}
   void raw(const std::string& s) {b.insert(b.end(), s.begin(), s.end());}
   void raw(const std::vector<unsigned char>& v) {b.insert(b.end(), v.begin(), v.end());}
};

// One f-stream record: recType, recFlag, recSize(auto), then body (union+payload).
inline std::vector<unsigned char> rec(uint8_t type, uint8_t flag,
                                      const std::vector<unsigned char>& body)
{
   W w;
   w.u8(type); w.u8(flag); w.u16((uint16_t)(4 + body.size()));
   w.raw(body);
   return w.b;
}

// Prepend an 8-byte monitor header and patch the packet length field.
inline std::vector<unsigned char> packet(char code, int32_t stod,
                                         const std::vector<unsigned char>& payload)
{
   W w;
   w.u8((uint8_t)code); w.u8(0); w.u16(0); w.u32((uint32_t)stod);
   w.raw(payload);
   uint16_t plen = (uint16_t)w.b.size();
   w.b[2] = plen >> 8; w.b[3] = plen & 0xff;
   return w.b;
}

// f-stream TOD (isTime) record spanning [tBeg, tEnd] with nTot following
// records (the decoder interpolates per-record times over that range).
inline std::vector<unsigned char> todRec(int32_t tBeg, int32_t tEnd,
                                         uint16_t nTot, int64_t sID)
{
   W body;
   body.u16(0);             // union: nRecs[0] (isXfr records)
   body.u16(nTot);          // union: nRecs[1] (records after the TOD)
   body.u32((uint32_t)tBeg);// tBeg
   body.u32((uint32_t)tEnd);// tEnd
   body.u64((uint64_t)sID); // sID
   return rec(2 /*isTime*/, 0, body.b);
}

// Degenerate TOD (tBeg == tEnd, no record count): every record in the packet
// is stamped with the window end, as before interpolation existed.
inline std::vector<unsigned char> todRec(int32_t tEnd, int64_t sID)
{
   return todRec(tEnd, tEnd, 0, sID);
}
}

#endif
