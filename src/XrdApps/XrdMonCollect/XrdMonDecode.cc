/******************************************************************************/
/*                                                                            */
/*                     X r d M o n D e c o d e . c c                          */
/*                                                                            */
/* This file is part of the XRootD software suite.                            */
/*                                                                            */
/* XRootD is free software: you can redistribute it and/or modify it under    */
/* the terms of the GNU Lesser General Public License as published by the     */
/* Free Software Foundation, either version 3 of the License, or (at your     */
/* option) any later version.                                                 */
/*                                                                            */
/* XRootD is distributed in the hope that it will be useful, but WITHOUT      */
/* ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or      */
/* FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public       */
/* License for more details.                                                  */
/*                                                                            */
/* You should have received a copy of the GNU Lesser General Public License   */
/* along with XRootD in a file called COPYING.LESSER (LGPL license) and file  */
/* COPYING (GPL license).  If not, see <http://www.gnu.org/licenses/>.        */
/******************************************************************************/

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

#include <unistd.h>

#include "XrdVersion.hh"

#include "XProtocol/XProtocol.hh"

#include "XrdApps/XrdMonCollect/XrdMonCompat.hh"
#include "XrdApps/XrdMonCollect/XrdMonDecode.hh"
#include "XrdApps/XrdMonCollect/XrdMonFilter.hh"
#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdNet/XrdNetAddr.hh"
#include "XrdNet/XrdNetIF.hh"
#include "XrdNet/XrdNetUtils.hh"
#include "XrdOuc/XrdOucTList.hh"
#include "XrdOuc/XrdOucJson.hh"
#include "XrdXrootd/XrdXrootdMonData.hh"

// The packet sequence which the map messages, the r-stream and the t-stream
// share (see Process). The name has the record types, because the monitoring
// reference has no name for it.
static const char* const kSeqShared = "map+r+t";

using json = nlohmann::json;

/******************************************************************************/
/*               N e t w o r k - o r d e r   r e a d e r s                    */
/******************************************************************************/

namespace
{
inline uint16_t rd16(const unsigned char* p)
   {return (uint16_t(p[0]) << 8) | uint16_t(p[1]);}

inline uint32_t rd32(const unsigned char* p)
   {return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16)
         | (uint32_t(p[2]) <<  8) |  uint32_t(p[3]);}

inline uint64_t rd64(const unsigned char* p)
   {return (uint64_t(rd32(p)) << 32) | uint64_t(rd32(p + 4));}

inline int16_t  ri16(const unsigned char* p) {return (int16_t) rd16(p);}
inline int32_t  ri32(const unsigned char* p) {return (int32_t) rd32(p);}
inline int64_t  ri64(const unsigned char* p) {return (int64_t) rd64(p);}

inline double   rdbl(const unsigned char* p)
   {uint64_t u = rd64(p); double d; std::memcpy(&d, &u, sizeof(d)); return d;}

// Extract the value of an `&key=value` (or leading `key=value`) field from a
// CGI-style string; returns empty if the key is absent.
//
std::string cgiVal(const std::string& s, const char* key)
{
   std::string k(key);
   std::size_t start;
   std::string amp = "&" + k + "=";
   auto pos = s.find(amp);
   if (pos != std::string::npos) start = pos + amp.size();
   else if (s.compare(0, k.size() + 1, k + "=") == 0) start = k.size() + 1;
   else return "";
   auto end = s.find('&', start);
   return s.substr(start, end == std::string::npos ? std::string::npos
                                                   : end - start);
}

// The user dictid that a 'T' or 'U' map record refers to: its "&Uc=" field.
// Returns 0, which is not a valid dictid, if the field is absent or malformed.
//
uint32_t userOf(const std::string& text)
{
   const std::string uc = cgiVal(text, "Uc");
   if (uc.empty() || uc.find_first_not_of("0123456789") != std::string::npos)
      return 0;
   return (uint32_t)strtoul(uc.c_str(), nullptr, 10);
}

// Name of a terminal-error category (XrdXrootdMonStatERR::catVal).
//
const char* errCatName(int c)
{
   switch(c)
         {case XrdXrootdMonStatERR::errOpen:  return "open";
          case XrdXrootdMonStatERR::errRead:  return "read";
          case XrdXrootdMonStatERR::errWrite: return "write";
          case XrdXrootdMonStatERR::errClose: return "close";
          case XrdXrootdMonStatERR::errClone: return "clone";
          default:                            return "unknown";
         }
}

// Format a Unix time as an ISO-8601 UTC string with millisecond precision.
// Record times interpolated within a reporting window (see DecodeFStream)
// carry sub-second estimates; whole-second inputs render as ".000".
// Zero/negative => empty.
//
std::string isoTime(double t)
{
   if (t <= 0) return "";
   time_t tt = (time_t)t;
   int    ms = (int)((t - (double)tt) * 1000.0);
   struct tm tmv;
   char buf[40];
   gmtime_r(&tt, &tmv);
   std::size_t n = strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmv);
   snprintf(buf + n, sizeof(buf) - n, ".%03dZ", ms);
   return buf;
}

// Best-effort classification of a host string as an IP literal vs a hostname.
// IPv6 if it contains ':'; IPv4 if non-empty and only digits and dots; else a
// hostname. The server may emit either, depending on its DNS-resolution config.
//
bool isIPLiteral(const std::string& h)
{
   if (h.empty()) return false;
   if (h.find(':') != std::string::npos) return true;   // IPv6
   for (char c : h) if (c != '.' && (c < '0' || c > '9')) return false;
   return true;                                          // IPv4 dotted-quad
}

// Registered-domain part of a host name (everything after the first label),
// lower-cased. Empty for an IP literal or a single-label name — i.e. when no
// LAN/WAN comparison can be made.
//
std::string hostDomain(const std::string& h)
{
   if (h.empty() || isIPLiteral(h)) return "";
   auto dot = h.find('.');
   if (dot == std::string::npos) return "";
   std::string d = h.substr(dot + 1);
   for (char& c : d) c = (char)std::tolower((unsigned char)c);
   return d;
}

// A loopback UDP source: the collector is co-located with the server it
// monitors, so the datagrams arrive from the local machine.
//
bool isLoopback(const std::string& ip)
{
   return ip == "::1" || ip.rfind("127.", 0) == 0
       || ip.rfind("::ffff:127.", 0) == 0;
}

// A loopback host name ("localhost", "localhost.localdomain", ...): the named
// counterpart of isLoopback(), produced when a server reverse-resolves a
// loopback peer. Replaced with the real FQDN just like a loopback literal is
// replaced with the public address.
//
bool isLocalName(const std::string& h)
{
   return h == "localhost" || h.rfind("localhost.", 0) == 0;
}

// Whether a '=' ident's &site= names a real storage cluster. This collector
// reads all.sitename as the cluster (eosalice, eoscms, ...), not the WLCG site:
// a site holds several storage systems, and only the cluster is on the wire. A
// value of only dots is XrdOucSiteName's sanitization of an all-invalid name
// (e.g. a stray XRDSITE env var inherited by a server with no all.sitename
// directive), so it carries no more information than an absent one.
//
bool clusterKnown(const std::string& s)
{
   return !s.empty() && s.find_first_not_of('.') != std::string::npos;
}

// The `cluster` label of a server whose ident has not arrived, or arrived
// without a usable name. A literal beats an empty string: it keeps
// `sum by (cluster)` honest about the gap instead of silently attributing it
// to nothing.
//
constexpr const char* kClusterUnknown = "unknown";

// Whether a '=' ident's &inst= names the daemon. "anon" is not a name: xrootd
// treats it and "unset" as the same value in both directions -- `-n anon`
// clears the instance name (XrdConfig.cc), and an unset one is filled back in
// as "anon" (XrdOucUtils::InstName). Reporting it as a service name would make
// every unnamed daemon in the world share one.
//
bool instKnown(const std::string& s)
{
   return !s.empty() && s != "anon";
}

// Whether an authentication method can put a genuine VO into the auth CGI's
// &o= (XrdSecEntity.vorg): gsi fills it from a VOMS attribute certificate,
// sss unpacks it from the trusted key-holder's registered entity, and the
// http(s) bridge forwards the VOMS-derived value from the TLS client cert.
// ztn never sets vorg at login (the token identity arrives on the 'T' stream,
// which takes precedence anyway) but is accepted as a token-class method.
// unix/krb5/pwd/host never convey a VO — anything a custom seclib puts there
// is noise, and surfaced as fake VOs in dashboards before this gate.
//
bool authConveysVO(const std::string& m)
{
   return m == "gsi" || m == "sss" || m == "ztn"
       || m == "https" || m == "http";
}

// Help text of the io families, shared by their call sites: XrdMetrics freezes
// a family's help and label schema at first use, so they must not drift.
constexpr const char* kIoTotalHelp =
   "file operations reported by the servers (the read/readv/write counts come "
   "from the fstat \"ops\" block, so they only move when it is configured)";

constexpr const char* kIoBytesHelp =
   "bytes moved by the servers, by direction (from the fstat \"xfr\" block, so "
   "unlike the read/readv/write counts of io_total these need no \"ops\")";

// Likewise for the live-state gauges, which LiveGauges publishes and the reap
// path parks at zero. Whichever runs first freezes the family's help.
constexpr const char* kFilesOpenHelp =
   "files currently open on the server";

constexpr const char* kAppBytesHelp =
   "bytes moved on behalf of each client application, by direction";

// Longest `app` label value kept. The name is client-supplied -- a site using
// xrd.appid for job identifiers or whole command lines would otherwise put
// unbounded strings in the exposition. Distinct applications sharing a prefix
// this long fold together, which is the cheaper failure.
constexpr std::size_t kAppLabelMax = 64;

// The application behind a file close, for the app_io_bytes_total label. The
// 'i'-stream appid is the more specific of the two when the site sets one;
// otherwise the client executable from the login's '&x='.
//
std::string appLabel(const json& a)
{
   std::string v;
   if (auto it = a.find("xrootd.app"); it != a.end() && it->is_string())
      v = it->get<std::string>();
   else if (auto it = a.find("user_agent.name"); it != a.end()
                                              && it->is_string())
      v = it->get<std::string>();
   if (v.empty()) return "unknown";
   if (v.size() > kAppLabelMax) v.resize(kAppLabelMax);
   return v;
}

constexpr const char* kServersHelp =
   "servers currently reporting to this collector, by storage cluster";

constexpr const char* kServerInfoHelp =
   "identity of each reporting server (always 1; the information is in the "
   "labels). The identity of a server which is gone, or which started again "
   "with another version, is removed";

constexpr const char* kSessionsOpenHelp =
   "client sessions currently open on the server (counted from the user "
   "dictionary, so zero unless the server's monitor config includes a "
   "\"user\" destination)";

constexpr const char* kExpiredUsersHelp =
   "user entries expired by the post-disconnect grace (--user-ttl) or the "
   "idle user TTL (--user-idle-ttl)";

// Cap on the per-session recent-file list (UserInfo::sRecent). The running
// session totals always cover every closed file; only this most-recent detail
// list is bounded, keeping a long-lived session's memory in check.
constexpr std::size_t kSessionFilesMax = 64;

// How long a clock-offset estimate is held before it is re-acquired from
// scratch (see NoteClock). Long enough that the running maximum sees many
// packets, short enough that a stepped or drifting server clock cannot leave a
// stale extreme in place indefinitely.
constexpr long kClockWindow = 3600;

// How far ahead of this collector's clock a session document's timestamp may
// land before it is snapped back to the collector's own time. An OTLP receiver
// enforces a future-timestamp grace of its own (Loki refuses anything more
// than 10 minutes ahead, and a refused body is lost), so the emitted stamp
// must stay comfortably inside that while still tolerating ordinary skew
// between the server's clock and ours.
constexpr double kMaxFutureSkew = 300;

// FNV-1a hash used to synthesize deterministic OpenTelemetry trace/span ids from
// the monitoring stream's own correlation keys (server incarnation, user dictid,
// file id). Deterministic ids let a downstream tracing backend stitch a client
// session (login -> per-file operation) back together with no wire change.
//
uint64_t fnv1a(const std::string& s, uint64_t seed)
{
   uint64_t h = seed;
   for (unsigned char c : s) {h ^= c; h *= 0x100000001b3ULL;}
   return h;
}
std::string hexOf(uint64_t v, int nbytes)
{
   static const char* d = "0123456789abcdef";
   std::string out((std::size_t)nbytes * 2, '0');
   for (int i = nbytes * 2 - 1; i >= 0; --i) {out[i] = d[v & 0xf]; v >>= 4;}
   return out;
}
// 16-byte (32-hex) OTel traceId keying a client session; 8-byte (16-hex) spanId.
// Two FNV streams with distinct seeds give the 128-bit trace id.
//
std::string traceIdOf(const std::string& key)
{
   return hexOf(fnv1a(key, 0xcbf29ce484222325ULL), 8)
        + hexOf(fnv1a(key, 0x9e3779b97f4a7c15ULL), 8);
}
std::string spanIdOf(const std::string& key)
{
   return hexOf(fnv1a(key, 0xcbf29ce484222325ULL), 8);
}
// Session (trace) key: sender + server incarnation + user dictid.
std::string sessKey(const std::string& src, int32_t stod, uint32_t userID)
{
   return src + "|" + std::to_string(stod) + "|" + std::to_string(userID);
}
// spanId of a file's span, shared by EmitClose and the t-stream so
// per-I/O detail records correlate under the same span the close emits.
std::string fileSpanId(const std::string& src, int32_t stod, uint32_t fileID)
{
   return spanIdOf(src + "|" + std::to_string(stod) + "|f"
                       + std::to_string(fileID));
}
// Unix seconds (possibly fractional, for interpolated record times) -> OTLP
// nanoseconds as a decimal string (OTLP encodes 64-bit times as strings; a
// JSON number would lose the low digits). The whole and fractional parts are
// converted separately so the epoch magnitude does not eat the sub-second
// digits. Empty for t<=0.
//
std::string unixNano(double secs)
{
   if (secs <= 0) return "";
   uint64_t whole = (uint64_t)secs;
   uint64_t ns    = whole * 1000000000ULL
                  + (uint64_t)((secs - (double)whole) * 1e9);
   return std::to_string(ns);
}
}

/******************************************************************************/
/*                    r e s o l v e L o c a l H o s t                         */
/******************************************************************************/

// The local FQDN, used as the hostname of a server reporting from the loopback
// address (where there is no useful name before the '=' ident arrives, so
// server.hostname otherwise showed the literal "::1"). Resolved once, from the
// constructor (i.e. at startup, before the receive loop begins), and reused for
// every loopback incarnation.
//
// The resolution is done here rather than lazily on the first loopback packet so
// the single-threaded UDP receive/serializer loop stays lookup-free by
// construction: MyHostName() can block on a name lookup. Only the loopback case
// is named this way — a remote server self-identifies its host on the '='
// (MAPIDNT) stream, which otelResource() already prefers; a blocking reverse-DNS
// lookup of an arbitrary remote IP is deliberately never done.
//
void XrdMonDecode::resolveLocalHost()
{
// MyHostName() hands back a strdup()ed copy the caller owns, and its default
// placeholder ("*unknown*") is neither an IP literal nor a local name, so it
// would sail through the filter below and be stamped into server.address on
// every loopback document. Ask for a null on failure instead and fall through
// to the gethostname() path.
//
   char* me = XrdNetUtils::MyHostName(nullptr);
   std::string h = me ? me : "";
   free(me);
   if (!h.empty() && !isIPLiteral(h) && !isLocalName(h)) localHost = h;

// When the advertised FQDN is itself a loopback name (a host whose
// "hostname -f" is localhost, common in containers), fall back to the kernel
// host name for the address lookup below; it usually resolves to the real
// interface addresses even when the canonical name does not.
//
   std::string lookup = localHost;
   if (lookup.empty())
      {char hn[256] = {0};
       if (!gethostname(hn, sizeof(hn) - 1) && *hn && !isLocalName(hn))
          lookup = hn;
      }
   if (lookup.empty()) return;

// Also resolve the name's own addresses once, caching the first public
// (non-loopback) address of each family. These stand in for loopback literals
// that would otherwise surface in client.address/server.address. On a multi-
// homed host the addresses the name resolves to are the ones remote peers
// would use, which makes them the canonical public identity.
//
   std::vector<XrdNetAddr> aVec;
   if (!XrdNetUtils::GetAddrs(lookup, aVec, nullptr, XrdNetUtils::allIPv64,
                              XrdNetUtils::NoPortRaw))
      for (XrdNetAddr& a : aVec)
          {if (a.isLoopback()) continue;
           std::string& slot = (a.isIPType(XrdNetAddrInfo::IPv4) || a.isMapped())
                             ? localIP4 : localIP6;
           if (!slot.empty()) continue;
           char buf[64];
           if (a.Format(buf, sizeof(buf), XrdNetAddrInfo::fmtAddr,
                        XrdNetAddrInfo::prefipv4 | XrdNetAddrInfo::noPortRaw) > 0)
              slot = buf;
          }

// Interface-scan fallback: when name resolution could not produce a non-
// loopback address for a family (common where /etc/hosts pins the host name
// to 127.0.1.1), take the first public — else first private — up interface
// address of that family instead.
//
   if (localIP4.empty() || localIP6.empty())
      {XrdOucTList* ifList = nullptr;
       if (XrdNetIF::GetIF(&ifList) > 0)
          {std::string pub4, prv4, pub6, prv6;
           while (ifList)
                 {std::string a = ifList->text;
                  if (a.size() > 1 && a.front() == '[' && a.back() == ']')
                     a = a.substr(1, a.size() - 2);
                  bool v6 = a.find(':') != std::string::npos;
                  std::string& slot = ifList->sval[1] ? (v6 ? prv6 : prv4)
                                                      : (v6 ? pub6 : pub4);
                  if (slot.empty()) slot = a;
                  XrdOucTList* next = ifList->next;
                  delete ifList; ifList = next;
                 }
           if (localIP4.empty()) localIP4 = !pub4.empty() ? pub4 : prv4;
           if (localIP6.empty()) localIP6 = !pub6.empty() ? pub6 : prv6;
          }
      }

// If the FQDN was unusable, name this host from a public address (a one-time
// reverse lookup — still at startup, never in the receive loop), falling back
// to the kernel host name.
//
   if (localHost.empty() && (!localIP4.empty() || !localIP6.empty()))
      {std::string spec = !localIP4.empty() ? localIP4
                                            : "[" + localIP6 + "]";
       XrdNetAddr na;
       const char* n = nullptr;
       if (!na.Set(spec.c_str(), 0)) n = na.Name();
       if (n && !isIPLiteral(n) && !isLocalName(n)) localHost = n;
          else localHost = lookup;
      }
}

/******************************************************************************/
/*                             p u b l i c F o r                              */
/******************************************************************************/

// The public stand-in for an address that would be emitted as a loopback
// literal: the cached local address of the same family, else the other
// family, else the FQDN, else the literal unchanged. Non-loopback input is
// returned as-is.
//
std::string XrdMonDecode::publicFor(const std::string& ip) const
{
   if (!resolveHosts || !isLoopback(ip)) return ip;
   const std::string& same  = (ip == "::1") ? localIP6 : localIP4;
   const std::string& other = (ip == "::1") ? localIP4 : localIP6;
   if (!same.empty())      return same;
   if (!other.empty())     return other;
   if (!localHost.empty()) return localHost;
   return ip;
}

/******************************************************************************/
/*                               s e t F i l e                                */
/******************************************************************************/

// Set the OpenTelemetry file.path, file.name, file.directory, and
// file.extension attributes from an LFN (skipping an empty path), plus the
// xrootd.dataset capture when a --dataset pattern is set. The pattern was
// compiled once at startup; it is matched once per emitted document, in the
// serializer thread — never in the UDP receive path.
//
void XrdMonDecode::setFile(json& a, const std::string& lfn) const
{
   if (lfn.empty()) return;
   a["file.path"] = lfn;
   auto slash = lfn.rfind('/');
   if (slash != std::string::npos && slash + 1 < lfn.size())
      {std::string name = lfn.substr(slash + 1);
       // Semconv file.extension: the last extension without the leading dot
       // ("gz" for .tar.gz); a dotfile (".bashrc") has none.
       auto dot = name.rfind('.');
       if (dot != std::string::npos && dot > 0 && dot + 1 < name.size())
          a["file.extension"] = name.substr(dot + 1);
       a["file.name"] = std::move(name);
      }
   if (slash != std::string::npos)
      a["file.directory"] = slash ? lfn.substr(0, slash) : "/";
   if (hasDataset)
      {regmatch_t m[2];
       if (!regexec(&datasetRe, lfn.c_str(), 2, m, 0)
           && m[1].rm_so >= 0 && m[1].rm_eo >= m[1].rm_so)
          a["xrootd.dataset"] = lfn.substr(m[1].rm_so, m[1].rm_eo - m[1].rm_so);
      }
}

/******************************************************************************/
/*                      S e t D a t a s e t R e g e x                         */
/******************************************************************************/

bool XrdMonDecode::SetDatasetRegex(const std::string& pattern)
{
   if (hasDataset) {regfree(&datasetRe); hasDataset = false;}
   if (pattern.empty()) return true;
   if (regcomp(&datasetRe, pattern.c_str(), REG_EXTENDED)) return false;
   hasDataset = true;
   return true;
}

/******************************************************************************/
/*                            S e r v e r F o r                               */
/******************************************************************************/

XrdMonDecode::Server& XrdMonDecode::ServerFor(const std::string& src,
                                              int32_t stod)
{
   std::string key = src;
   key += '|';
   key += std::to_string(stod);
   Server& srv = servers[key];
   srv.stod     = stod;
   srv.lastSeen = Now();   // for idle-incarnation reaping

// Record the sender's hostname once per server incarnation (cached in the
// Server), so the per-document otelResource() stays lookup-free. Only a loopback
// sender is named here, from the process-wide local FQDN (itself resolved at
// most once); a '=' ident host still takes precedence in otelResource().
//
   if (resolveHosts && !srv.resolved)
      {std::string ip = src.substr(0, src.rfind(':'));
       if (isLoopback(ip)) srv.resolvedHost = localHost;
       srv.resolved = true;
      }

// Label a newly seen incarnation. Empty mtrServer is the marker: ServerName
// never returns "" (the numeric source IP is its floor), so this runs once per
// incarnation here and again from DecodeIdent when the identity lands.
//
   if (srv.mtrServer.empty()) {LabelServer(srv, src); ServerGauges();}
   return srv;
}

/******************************************************************************/
/*                            S e r v e r N a m e                             */
/******************************************************************************/

std::string XrdMonDecode::ServerName(const Server& srv,
                                     const std::string& src) const
{
// Precedence: the '=' ident's advertised host (when it is a real name, not an
// IP literal — "localhost" is renamed to the real FQDN), else the reverse-
// resolved sender, else the numeric source IP with loopback replaced by the
// public address. Only a loopback sender is ever reverse-resolved (see
// SetResolveHosts), so for a remote server this is the ident host or the IP.
//
   if (!srv.ident.host.empty() && !isIPLiteral(srv.ident.host))
      return (resolveHosts && isLocalName(srv.ident.host) && !localHost.empty())
           ? localHost : srv.ident.host;
   if (!srv.resolvedHost.empty()) return srv.resolvedHost;
   return publicFor(src.substr(0, src.rfind(':')));   // strip the UDP port
}

/******************************************************************************/
/*                           L a b e l S e r v e r                            */
/******************************************************************************/

void XrdMonDecode::LabelServer(Server& srv, const std::string& src)
{
   srv.mtrCluster = clusterKnown(srv.ident.site) ? srv.ident.site
                                                 : kClusterUnknown;
   srv.mtrServer  = ServerName(srv, src);
}

/******************************************************************************/
/*                          S e r v e r G a u g e s                           */
/******************************************************************************/

void XrdMonDecode::ServerGauges()
{
   if (!metrics) return;

// Count distinct servers, not incarnations: a server that restarted has two
// until the old one is reaped, and it is still one server.
//
   std::unordered_map<std::string, std::unordered_set<std::string>> byCluster;
   for (const auto& [key, s] : servers)
       byCluster[s.mtrCluster].insert(s.mtrServer);

   for (const auto& [cluster, names] : byCluster)
       metrics->gaugeSeries("servers", kServersHelp, {{"cluster", cluster}})
               = (double)names.size();

   for (const auto& cluster : mtrClusters)
       if (!byCluster.count(cluster))
          metrics->gaugeSeries("servers", kServersHelp, {{"cluster", cluster}})
                  = 0.0;

   mtrClusters.clear();
   for (const auto& [cluster, names] : byCluster) mtrClusters.insert(cluster);
}

/******************************************************************************/
/*                            S e r v e r I n f o                             */
/******************************************************************************/

void XrdMonDecode::ServerInfo(const Server& srv, const std::string& ip,
                              bool live)
{
   if (!metrics) return;

// service_name carries the '=' ident's &inst= (the daemon's -n name: "fst" or
// "mgm" in an EOS deployment), the same value otelResource puts in
// service.name. It is a payload label here rather than a label on every family
// because the cluster is the aggregation axis; a plain `instance` would also
// collide with the `instance` Prometheus attaches at scrape time.
//
// An identity which is not live any more is removed, not set to zero: a server
// which starts again with another version would leave one series for each
// version which it had.
//
   const std::vector<XrdMetrics::ConstLabel> id =
                  {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer},
                   {"ip", ip},
                   {"instance_name", srv.ident.inst},
                   {"program", srv.ident.pgm},
                   {"version", srv.ident.ver}};
   if (live) metrics->gaugeSeries("server_info", kServerInfoHelp, id) = 1.0;
      else   metrics->removeSeries(id);
}

/******************************************************************************/
/*                    R e m o v e S e r v e r S e r i e s                     */
/******************************************************************************/

// Remove all the series with the labels of a server, when no server entry has
// these labels any more. Each series of a server has both labels. Without
// this, the series of a server which is gone, and the series under the source
// address which a server has before its '=' record comes, stay in each scrape
// until the collector stops.
//
void XrdMonDecode::RemoveServerSeries(const std::string& cluster,
                                      const std::string& server,
                                      const Server* gone)
{
   if (!metrics || server.empty()) return;

   for (const auto& [key, s] : servers)
       if (&s != gone && s.mtrServer == server && s.mtrCluster == cluster)
          return;

   metrics->removeSeries({{"cluster", cluster}, {"server", server}});
}

/******************************************************************************/
/*                            L i v e G a u g e s                             */
/******************************************************************************/

void XrdMonDecode::LiveGauges(const Server& srv)
{
   if (!metrics) return;

   const std::vector<XrdMetrics::ConstLabel> id =
      {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}};

   metrics->gaugeSeries("files_open",    kFilesOpenHelp,    id)
           = (double)srv.files.size();
   metrics->gaugeSeries("sessions_open", kSessionsOpenHelp, id)
           = (double)srv.sessions;
}

/******************************************************************************/
/*                         o t e l R e s o u r c e                            */
/******************************************************************************/

void XrdMonDecode::otelResource(json& j, const std::string& src, int32_t stod,
                                const Server& srv)
{
   json& r = j["resource"];

   // server.address is the single canonical server-name field (a separate
   // host.name would always duplicate it). ServerName() is shared with the
   // Prometheus `server` label so both name a server the same way.
   //
   std::string name = ServerName(srv, src);

   // The three service.* attributes carry the whole of the server's identity,
   // as the OTel service conventions define them:
   //
   //   service.namespace  all.sitename -- the storage cluster, the group the
   //                      other two are unique within (also the `cluster`
   //                      metric label, byte for byte).
   //   service.name       the daemon's -n name ("fst", "mgm"), falling back to
   //                      the program name, which is what semconv prescribes
   //                      when a service has not been named.
   //   service.instance.id  <address>:<port>. It MUST be unique per instance
   //                      of a (namespace, name) pair, so it cannot be &inst=:
   //                      that is "fst" on all hundred FSTs of an instance.
   //                      Address and port are unique among daemons running at
   //                      once and stable across restarts, which semconv
   //                      prefers. The f-stream sID is unique too, but stays 0
   //                      until an f-stream record arrives, so it cannot
   //                      identify an ident-only document; it keeps its own
   //                      vendor key below.
   //
   r["service.name"]        = instKnown(srv.ident.inst) ? srv.ident.inst
                            : srv.ident.pgm.empty()     ? "xrootd"
                                                        : srv.ident.pgm;
   r["service.instance.id"] = srv.ident.port > 0
                            ? name + ":" + std::to_string(srv.ident.port)
                            : name;
   r["server.address"]      = name;
   if (srv.ident.port > 0)       r["server.port"]            = srv.ident.port;
   // The numeric address from which the server sends its records, without
   // the UDP port: semconv host.ip, a list of the addresses of the host
   // without the loopback ones. server.address is a name when the server
   // gives one, so a consumer which wants the address has it here.
   if (std::string ip = publicFor(src.substr(0, src.rfind(':')));
       isIPLiteral(ip))
      r["host.ip"] = json::array({ip});
   if (!srv.ident.ver.empty())   r["service.version"]        = srv.ident.ver;
   // Documents omit an unknown cluster rather than writing kClusterUnknown:
   // absence is the natural "not set" in a document, while a metric label has
   // no such spelling and uses the literal.
   if (clusterKnown(srv.ident.site)) r["service.namespace"]  = srv.ident.site;
   if (!srv.ident.pgm.empty())   r["process.executable.name"] = srv.ident.pgm;
   // The site comes from this collector's configuration, not from the server:
   // it is not on the wire, and one collector serves one site. Still a resource
   // attribute rather than a scope field, because it describes where the
   // reporting server sits -- and because Loki promotes resource attributes to
   // stream labels, while the scope is fixed by the OTLP sink.
   if (!site.empty())            r["xrootd.site"]            = site;
   if (srv.sID)                  r["xrootd.server.id"]       = srv.sID;
   r["xrootd.server.incarnation"] = stod;             // incarnation key
}

/******************************************************************************/
/*                            o t e l B e g i n                               */
/******************************************************************************/

void XrdMonDecode::otelBegin(json& j, const char* eventName, double tSecs,
                             bool error)
{
   j["scope"]["name"]    = "xrdmoncollect";
   j["scope"]["version"] = XrdVERSION;
   if (tSecs > 0)
      {j["@timestamp"]   = isoTime(tSecs);
       j["timeUnixNano"] = unixNano(tSecs);
      }
   j["observedTimeUnixNano"] = unixNano((int64_t)Now());
   j["severityNumber"] = error ? 17 : 9;               // OTel SeverityNumber
   j["severityText"]   = error ? "ERROR" : "INFO";
   // The event name lives in the top-level EventName LogRecord field (its
   // semconv home since the event.name attribute was deprecated), duplicated
   // as the attribute because Loki only surfaces attributes as queryable
   // structured metadata (grafana/loki#19260) — drop the attribute once Loki
   // learns the field.
   j["eventName"] = eventName;
   j["attributes"]["event.name"] = eventName;
}

/******************************************************************************/
/*                             e m i t S p a n                                */
/******************************************************************************/

void XrdMonDecode::emitSpan(const json& src, const char* name, double tBeg,
                            double tEnd, const std::string& parentSpanId)
{
   if (!emitSpans || (!doc && !tree)) return;

// A span reuses the log record's resource, event attributes and trace/span ids,
// but swaps the log envelope (severity/timeUnixNano) for the OTLP span fields
// (name/kind/start-end/status), so a tracing backend gets a real span while the
// log keeps the detail. The ids match the log's, so the two correlate.
//
   json sp;
   sp["resource"] = src.at("resource");
   if (src.contains("scope"))      sp["scope"]      = src["scope"];
   if (src.contains("attributes")) sp["attributes"] = src["attributes"];
   sp["traceId"] = src.value("traceId", std::string());
   sp["spanId"]  = src.value("spanId",  std::string());
   if (!parentSpanId.empty()) sp["parentSpanId"] = parentSpanId;

   sp["name"] = name;
   sp["kind"] = "SPAN_KIND_SERVER";
   if (tBeg > 0)
      {sp["startTimeUnixNano"] = unixNano(tBeg);
       sp["@timestamp"]        = isoTime(tBeg);
      }
   sp["endTimeUnixNano"] = unixNano(tEnd > 0 ? tEnd : tBeg);

   json status;
   if (src.value("severityText", std::string()) == "ERROR")
      {status["code"] = "STATUS_CODE_ERROR";
       if (src.contains("attributes") &&
           src["attributes"].contains("error.type"))
          status["message"] = src["attributes"]["error.type"];
      }
      else status["code"] = "STATUS_CODE_OK";
   sp["status"] = status;

   stats.spans++;
   if (tree) tree(sp);
   if (doc)  doc(XrdMonDump(sp));
}

/******************************************************************************/
/*                              e m i t D o c                                 */
/******************************************************************************/

// The one place a finished document reaches the sinks. The filter runs here, at
// the very end of the pipeline, so everything it might suppress has already been
// folded into the correlation state, the session rollups and the Prometheus
// series: filtering changes what is exported, never what is measured.
//
// The tree sink sees the document as built; the text sink is the only reason it
// is ever serialized, so a collector whose only consumer re-encodes the tree
// (OTLP) pays no dump at all.
//
bool XrdMonDecode::emitDoc(json& j, const Server& srv)
{
   if (!doc && !tree) return false;
   if (filter && !filter->Apply(j)) {stats.filtered++; return false;}

// Every document goes out through here, whatever produced it, so this is where
// they are counted, off the same cached label the rest of the series use.
//
   if (metrics)
      metrics->counterSeries("documents_total",
                       "documents emitted to the sinks (after filtering)",
                       {{"cluster", srv.mtrCluster}}) += 1;

   if (tree) tree(j);
   if (doc)  doc(XrdMonDump(j));
   return true;
}

/******************************************************************************/
/*                         o t e l I d e n t i t y                            */
/******************************************************************************/

std::string XrdMonDecode::otelIdentity(json& a, Server& srv,
                                       uint32_t userID)
{
   std::string vo;

   auto uit = srv.users.find(userID);
   if (uit != srv.users.end())
      {UserInfo& u = uit->second;
       // A referenced session is active: keep it warm, and restamp the clock
       // the idle TTL measures. srv.lastSeen is this packet's arrival, stamped
       // once in ServerFor, so this costs no clock read per document.
       Touch(u.lru);
       u.lastSeen = srv.lastSeen;
       if (!u.user.empty())       a["user.name"]            = u.user;
       // The '&n=' login distinguished name is the authenticated subject:
       // semconv user.id. A 'T' token subject (below) is preferred and
       // overwrites this, as the token block runs after the user block.
       if (!u.dn.empty())         a["user.id"]              = u.dn;
       // Access protocol (descriptor prot): semconv network.protocol.name,
       // plus url.scheme when the session came in over HTTP(S).
       if (!u.prot.empty())
          {if (u.prot == "http" || u.prot == "https")
              {a["url.scheme"]           = u.prot;
               a["network.protocol.name"] = "http";
              }
              else a["network.protocol.name"] = u.prot;
          }
       if (!u.authMethod.empty()) a["xrootd.auth.method"]   = u.authMethod;
       // The organization ('&o=') as the server sent it, for each method.
       // xrootd.vo below has it only for a method which can give a VO. The
       // entry keeps a second copy only when the two differ.
       if (const std::string& org = u.vo.empty() ? u.org : u.vo; !org.empty())
          a["xrootd.auth.organization"] = org;
       // '&m=' is XrdSecEntity::moninfo: free text which a security plugin or
       // a site sets for monitoring.
       if (!u.monInfo.empty())    a["xrootd.auth.moninfo"]  = u.monInfo;
       // Client endpoint: semconv wants client.address to carry the resolved
       // name, with the IP only as a fallback. A name may come from the
       // descriptor '@host' or the auth-reported '&h=' — whichever resolves to
       // a real hostname (the *server* does any DNS at login time, never the
       // receive path). Loopback "localhost" names are renamed to this host's
       // public identity. When a name wins, the numeric IP (the '&a=' login CGI
       // or an IP-literal host) is kept as network.peer.address (the direct
       // peer).
       auto nameOf = [&](const std::string& h) -> std::string
          {if (h.empty() || isIPLiteral(h)) return std::string();
           if (isLocalName(h))
              return (resolveHosts && !localHost.empty()) ? localHost
                                                          : std::string();
           return h;
          };
       std::string cname = nameOf(u.host);
       if (cname.empty()) cname = nameOf(u.authHost);
       std::string cip = !u.addr.empty()          ? publicFor(u.addr)
                       : (isIPLiteral(u.host)     ? publicFor(u.host)
                       : (isIPLiteral(u.authHost) ? publicFor(u.authHost)
                                                  : std::string()));
       std::string caddr = !cname.empty() ? cname : cip;
       if (!caddr.empty())
          {a["client.address"] = caddr;
           if (!cip.empty() && cip != caddr) a["network.peer.address"] = cip;
           a["network.transport"] = "tcp";   // all XRootD/HTTP traffic is TCP
           if      (u.ipVersion == 4) a["network.type"] = "ipv4";
           else if (u.ipVersion == 6) a["network.type"] = "ipv6";
           if (!u.site.empty())      a["xrootd.client.site"]    = u.site;
          }
       // Client software as the semconv user agent: the executable name ('&x=')
       // is user_agent.name (falling back to "xrootd" when only a client
       // release is known), the xrootd client release ('&R=') its version, and
       // the XRD_MONINFO string ('&y=') the raw user_agent.original. These do
       // not depend on a client address being present.
       if (!u.appName.empty() || !u.clientVer.empty())
          a["user_agent.name"] = u.appName.empty() ? "xrootd" : u.appName;
       if (!u.clientVer.empty()) a["user_agent.version"]  = u.clientVer;
       if (!u.appInfo.empty())   a["user_agent.original"] = u.appInfo;
       // The un-interpreted 'i'-stream application blob, only when it adds
       // information over the '&y=' XRD_MONINFO string already carried above.
       auto iit = srv.infos.find(u.raw);
       if (iit != srv.infos.end())
          {Touch(iit->second.lru);
           if (iit->second.val != u.appInfo)
              a["xrootd.app"] = iit->second.val;
          }
       // VO/role/groups: prefer the token ('T'); fall back to the auth CGI.
       // The role lives in the semconv user.roles (a string array); VO and
       // groups have no semconv home and stay under the xrootd.* vendor
       // namespace -- not wlcg.*, since XRootD serves communities that are not
       // WLCG (SKA, OSG) and the fields mean the same thing to all of them.
       if (!u.vo.empty())     {vo = u.vo;         a["xrootd.vo"]     = u.vo;}
       if (!u.role.empty())   a["user.roles"]    = json::array({u.role});
       if (!u.groups.empty()) a["xrootd.groups"] = u.groups;
      }

   // Token identity ('T' stream) and experiment/activity ('U' stream) are
   // keyed by the same user dictid as the 'u' map.
   auto tit = srv.tokens.find(userID);
   if (tit != srv.tokens.end())
      {const TokenInfo& t = tit->second;
       Touch(t.lru);
       // The token replaces the name and the id of the login below. Keep the
       // values of the login beside it: a consumer can need both (the record
       // of the OSG collector has the two identities). xrootd.login.name is
       // present for each session with a token, also when the name is the
       // same, so it also tells that a token gave user.name and user.id.
       if (uit != srv.users.end())
          {a["xrootd.login.name"] = uit->second.user;
           if (!uit->second.dn.empty()) a["xrootd.login.id"] = uit->second.dn;
          }
       if (!t.subject.empty()) a["user.id"]     = t.subject;
       // The token's (possibly mapped) username is authoritative over the
       // descriptor's unverified unix name; prefer it for semconv user.name.
       if (!t.username.empty()) a["user.name"]  = t.username;
       if (!t.vo.empty())     {vo = t.vo;        a["xrootd.vo"]     = t.vo;}
       if (!t.role.empty())    a["user.roles"]    = json::array({t.role});
       if (!t.groups.empty())  a["xrootd.groups"] = t.groups;
      }
   auto ait = srv.activity.find(userID);
   if (ait != srv.activity.end())
      {Touch(ait->second.lru);
       int expId = ait->second.experiment;
       int actId = ait->second.activity;
       if (expId) a["scitags.experiment_id"] = expId;
       if (actId) a["scitags.activity_id"]   = actId;

       // Map the numeric SciTags ids to human names via the loaded registry.
       // The names stand on their own (dashboards group by them); they are
       // deliberately not folded into xrootd.vo, which carries only genuine VO
       // information from the token or a VO-bearing auth method. The lock
       // covers a background refresh thread swapping the registry; lookups
       // copy out the names.
       std::string expName, actName;
       {std::lock_guard<std::mutex> lk(scitagsMtx);
        if (expId)
           {auto eit = sciExp.find(expId);
            if (eit != sciExp.end()) expName = eit->second;
           }
        if (expId && actId)
           {auto kit = sciAct.find(((long long)expId << 32) | actId);
            if (kit != sciAct.end()) actName = kit->second;
           }
       }
       if (!expName.empty()) a["scitags.experiment"] = expName;
       if (!actName.empty()) a["scitags.activity"]   = actName;
      }

   return vo;
}

/******************************************************************************/
/*                          f o l d S e s s i o n                             */
/******************************************************************************/

void XrdMonDecode::foldSession(Server& srv, uint32_t userID,
                               const std::string& lfn, int64_t rdBytes,
                               int64_t rvBytes, int64_t wrBytes, bool error)
{
   if (!emitSessions) return;              // session correlation disabled
   auto uit = srv.users.find(userID);
   if (uit == srv.users.end()) return;     // user dictid unknown -> nothing to do
   UserInfo& u = uit->second;

// The direction of a close is the direction of the file: any write bytes make
// it a write. Its byte totals are folded in whole, though -- a file both read
// and written contributes to both, which a single "moved" figure could not say.
//
   const bool write = wrBytes > 0;

   u.sFiles++;
   if (write) u.sWrites++; else u.sReads++;
   if (error) u.sErrors++;
   u.sReadBytes  += rdBytes;
   u.sReadvBytes += rvBytes;
   u.sWriteBytes += wrBytes;

   const int64_t bytes = write ? wrBytes : rdBytes + rvBytes;
   u.sRecent.push_back(UserInfo::FileSummary{lfn, bytes, write});
   if (u.sRecent.size() > kSessionFilesMax) u.sRecent.pop_front();

// The rollup grew; re-charge the entry against the budget and keep it warm (an
// active session is one whose files are still closing).
//
   Recharge(u.lru, bytesOf(u));
   Touch(u.lru);
   u.lastSeen = srv.lastSeen;
}

/******************************************************************************/
/*                           N o t e A c t i v e                              */
/******************************************************************************/

void XrdMonDecode::NoteActive(Server& srv, uint32_t userID, double tBeg,
                              double tEnd)
{
   if (!emitSessions || !userID || tBeg <= 0) return;
   auto uit = srv.users.find(userID);
   if (uit == srv.users.end()) return;
   UserInfo& u = uit->second;

// An instant leaves tEnd unset; a close passes the whole open -> close extent,
// since the span it emits covers both ends and only the close record is in a
// position to report them together. A producer with the pair inverted must not
// be able to narrow either bound.
//
   if (tEnd < tBeg) tEnd = tBeg;

// The session was demonstrably alive across this record, so it bounds the login
// from above and the disconnect from below. Tracked over every record naming
// the session rather than over closes alone: an open is the earliest thing the
// f stream reports for a file and precedes its close by the whole operation,
// while an I/O trace or a redirect can be the only thing a session ever
// produces.
//
   if (u.sFirst <= 0 || tBeg < u.sFirst) u.sFirst = tBeg;
   if (tEnd > u.sLast)                   u.sLast  = tEnd;
}

/******************************************************************************/
/*                            N o t e L o g i n                               */
/******************************************************************************/

void XrdMonDecode::NoteLogin(Server& srv, uint32_t userID, double tRec,
                             int32_t csec)
{
   if (!emitSessions || !userID || tRec <= 0 || csec < 0) return;
   auto uit = srv.users.find(userID);
   if (uit == srv.users.end()) return;   // no session to hang it on

// The server measured this duration itself, so the difference is a login time
// in the server's own clock with no estimation anywhere. A duplicated record
// must not be able to push the login later.
//
   const int32_t t = (int32_t)(tRec - (double)csec);
   if (t > 0 && (uit->second.sLogin == 0 || t < uit->second.sLogin))
      uit->second.sLogin = t;
}

/******************************************************************************/
/*                          o t e l S e s s i o n                             */
/******************************************************************************/

void XrdMonDecode::otelSession(json& a, const UserInfo* u, double sBeg,
                               double sEnd)
{
// The rollup reads as zero rather than being omitted when the login record was
// never seen: a consumer gets the same field set from every session document.
//
   a["xrootd.session.files"]  = u ? u->sFiles  : 0u;
   a["xrootd.session.reads"]  = u ? u->sReads  : 0u;
   a["xrootd.session.writes"] = u ? u->sWrites : 0u;
   if (u && u->sErrors)     a["xrootd.session.errors"]      = u->sErrors;
   if (u && u->sReadBytes)  a["xrootd.session.read_bytes"]  = u->sReadBytes;
   if (u && u->sReadvBytes) a["xrootd.session.readv_bytes"] = u->sReadvBytes;
   if (u && u->sWriteBytes) a["xrootd.session.write_bytes"] = u->sWriteBytes;

// sessionSpanOf guarantees a usable, ordered pair, so the three time fields are
// unconditional: a consumer never has to handle their absence, and the root
// span always carries a start.
//
   a["xrootd.session.start_time"] = isoTime(sBeg);
   a["xrootd.session.end_time"]   = isoTime(sEnd);
   a["xrootd.session.duration"]   =
      std::round(std::max(0.0, sEnd - sBeg) * 1000.0) / 1000.0;

   if (u && !u->sRecent.empty())
      {json files = json::array();
       for (const auto& f : u->sRecent)
          {json fj;
           fj["file.path"]             = f.lfn;
           fj["xrootd.operation.name"] = f.write ? "write" : "read";
           fj["xrootd.bytes"]          = f.bytes;
           files.push_back(std::move(fj));
          }
       a["xrootd.session.recent_files"] = std::move(files);
      }
}

/******************************************************************************/
/*                          L o a d S c i t a g s                             */
/******************************************************************************/

bool XrdMonDecode::LoadScitags(const std::string& path)
{
   std::ifstream in(path);
   if (!in) return false;
   std::ostringstream ss;
   ss << in.rdbuf();
   return LoadScitagsJson(ss.str());
}

bool XrdMonDecode::LoadScitagsJson(const std::string& text)
{
   json doc;
   try    {doc = json::parse(text);}
   catch (const std::exception&) {return false;}

   auto exps = doc.find("experiments");
   if (exps == doc.end() || !exps->is_array()) return false;

// Build the new tables outside the lock, then swap them in. A failed/partial
// parse never reaches here, so the live registry is only ever replaced whole.
//
   std::unordered_map<int, std::string>       exp;
   std::unordered_map<long long, std::string> act;
   for (const auto& e : *exps)
      {if (!e.contains("expId")) continue;
       int expId = e["expId"].get<int>();
       if (e.contains("expName") && e["expName"].is_string())
          exp[expId] = e["expName"].get<std::string>();
       auto acts = e.find("activities");
       if (acts == e.end() || !acts->is_array()) continue;
       for (const auto& a : *acts)
          {if (!a.contains("activityId") || !a.contains("activityName")) continue;
           int actId = a["activityId"].get<int>();
           act[((long long)expId << 32) | actId] =
                  a["activityName"].get<std::string>();
          }
      }

   std::lock_guard<std::mutex> lk(scitagsMtx);
   sciExp.swap(exp);
   sciAct.swap(act);
   return true;
}

/******************************************************************************/
/*                  S a v e S t a t e  /  L o a d S t a t e                   */
/******************************************************************************/

namespace
{
// On-disk state format version. Bump whenever the persisted shape changes; a
// mismatched snapshot is discarded on load (one restart's blind window instead
// of misdecoded state). v2: per-stream pseq tracking. v3: session rollups count
// by direction rather than by whole-file/partial, so the old counters cannot be
// carried across -- their names would restore, their meaning would not. v4: the
// token and activity maps are keyed by the user dictid, not by the dictid of
// their record. v5: one JSON object on each line, not one document.
constexpr int kStateVersion = 5;

// One list of Stats counters shared by save and load so they cannot diverge.
#define XRDMON_STATS_FIELDS(X) \
   X(packets) X(malformed) X(records) X(mapUser) X(mapPath) X(mapInfo)    \
   X(mapIdnt) X(mapTokn) X(mapUeac) X(opens) X(closes) X(xfrs) X(discs)   \
   X(docs) X(failed) X(orphanCls) X(staleOpens) X(traces) X(gevents)      \
   X(redirs) X(spans) X(frmEvents) X(lost) X(evicted) X(reaped)            \
   X(superseded) X(expiredUsers) X(memFloored) X(unknown) X(badUtf8)
}

// The snapshot is JSON Lines: one object on each line, each with a "kind".
//
//    header    version, save time, statistics, g-stream baselines
//    server    one incarnation; the entry lines up to the next server line
//              belong to it
//    user, file, path, info, token, activity
//              one entry of the incarnation
//    end       the counts of server and entry lines, as a check
//
// SaveState and LoadState handle one line at a time, so neither needs more
// memory than the state itself plus one entry. A document with the whole state
// would need a tree and a text of it, each as large as the state or larger, at
// the moment when the process is closest to its memory limit. The end line
// shows that the save completed: without it LoadState restores nothing.
//
bool XrdMonDecode::SaveState(const std::string& path) const
{
// Atomic write: a partial .tmp never replaces a good snapshot.
//
   std::string tmp = path + ".tmp";
   std::ofstream out(tmp, std::ios::trunc);
   if (!out) return false;

   auto put = [&out](const json& line) {out << XrdMonDump(line) << '\n';};

   {json h;
    h["kind"]    = "header";
    h["version"] = kStateVersion;
    h["saved"]   = (int64_t)time(nullptr);
    json& jst = h["stats"];
// .get(), because basic_json's assignment is a template and so never sees the
// counter's conversion operator.
#define X(fld) jst[#fld] = stats.fld.get();
    XRDMON_STATS_FIELDS(X)
#undef X
    h["gsprev"] = gsPrev;
    put(h);
   }

// Oldest incarnation first, so that the LRU order which LoadState rebuilds
// approximates recency (the entries of a long-idle server evict first).
//
   std::vector<std::pair<const std::string*, const Server*>> order;
   order.reserve(servers.size());
   for (const auto& [key, s] : servers) order.emplace_back(&key, &s);
   std::sort(order.begin(), order.end(),
             [](const auto& a, const auto& b)
               {return a.second->lastSeen < b.second->lastSeen;});

   uint64_t nEntries = 0;
   for (const auto& [keyP, sP] : order)
      {const Server& s = *sP;
       json o;
       o["kind"] = "server";
       o["key"]  = *keyP;
       o["sid"]  = s.sID;
       o["pseq"] = s.lastPseq;   // one entry for each packet sequence
       o["seen"] = (int64_t)s.lastSeen;
       o["clkoff"] = s.clkOff;
       o["resolved"] = s.resolved;
       if (!s.resolvedHost.empty()) o["rhost"]    = s.resolvedHost;
       if (!s.identRaw.empty())     o["identraw"] = s.identRaw;
       o["ident"] = {{"site", s.ident.site}, {"host", s.ident.host},
                     {"inst", s.ident.inst}, {"pgm",  s.ident.pgm},
                     {"ver",  s.ident.ver},  {"user", s.ident.user},
                     {"port", s.ident.port}};
       put(o);

       for (const auto& [id, u] : s.users)
          {
           // A spent session is never worth carrying across a restart, and
           // skipping it is safe by proof rather than by judgement: the
           // disconnect ran DropUserFiles, which erased every open file of
           // the session from s.files, so a disc user owns no persisted
           // open-file entry and dropping it cannot orphan a close in the
           // snapshot. The straggling close the grace exists for cannot arrive
           // during a restart either. This is most of what a long-running
           // collector was writing out and reading back.
           if (u.disc) continue;

           json e = {{"kind", "user"},      {"id",     id},
                     {"raw",  u.raw},       {"user",   u.user},
                     {"prot", u.prot},      {"host",   u.host},
                     {"addr", u.addr},      {"ahost",  u.authHost},
                     {"dn",   u.dn},        {"auth",   u.authMethod},
                     {"vo",   u.vo},        {"role",   u.role},
                     {"groups", u.groups},  {"cver",   u.clientVer},
                     {"app",  u.appName},   {"info",   u.appInfo},
                     {"site", u.site},      {"ipv",    u.ipVersion},
                     {"conn", (int64_t)u.connT},
                     {"ls",   (int64_t)u.lastSeen},
                     {"disc", u.disc}};
           if (!u.org.empty())     e["org"]  = u.org;
           if (!u.monInfo.empty()) e["minfo"] = u.monInfo;
           // A session that has opened but not yet closed anything still knows
           // when it began, and that is exactly the session whose start used to
           // go missing, so the times alone are enough to write the block.
           if (u.sFiles || u.sErrors || u.sLogin || u.sFirst)
              {json& ss = e["session"];
               ss = {{"files", u.sFiles},      {"rds",   u.sReads},
                     {"wrs",   u.sWrites},     {"errs",  u.sErrors},
                     {"rb",    u.sReadBytes},  {"rvb",   u.sReadvBytes},
                     {"wb",    u.sWriteBytes}, {"login", u.sLogin},
                     {"first", u.sFirst},      {"last",  u.sLast}};
               json& fr = ss["recent"] = json::array();
               for (const auto& f : u.sRecent)
                   fr.push_back({{"lfn", f.lfn}, {"b", f.bytes},
                                 {"w", f.write}});
              }
           put(e); nEntries++;
          }

       for (const auto& [id, f] : s.files)
          {put({{"kind", "file"},  {"id",   id},
                {"lfn",  f.lfn},   {"user", f.user},
                {"fsz",  f.fsz},   {"topen", f.tOpen},
                {"rw",   f.rw}});
           nEntries++;
          }

       for (const auto& [id, e] : s.paths)
          {put({{"kind", "path"}, {"id", id}, {"val", e.val}}); nEntries++;}

       for (const auto& [k, e] : s.infos)
          {put({{"kind", "info"}, {"key", k}, {"val", e.val}}); nEntries++;}

       for (const auto& [id, t] : s.tokens)
          {put({{"kind", "token"},   {"id",   id},
                {"sub",  t.subject}, {"name", t.username},
                {"vo",   t.vo},      {"role", t.role},
                {"groups", t.groups}});
           nEntries++;
          }

       for (const auto& [id, a] : s.activity)
          {put({{"kind", "activity"}, {"id", id},
                {"exp", a.experiment}, {"act", a.activity}});
           nEntries++;
          }

       // A full disk shows here, not after the whole state went nowhere.
       if (!out) {out.close(); unlink(tmp.c_str()); return false;}
      }

   put({{"kind", "end"}, {"servers", (uint64_t)order.size()},
        {"entries", nEntries}});
   out.flush();
   if (!out) {out.close(); unlink(tmp.c_str()); return false;}
   out.close();
   if (std::rename(tmp.c_str(), path.c_str()) != 0)
      {unlink(tmp.c_str()); return false;}
   return true;
}

bool XrdMonDecode::LoadState(const std::string& path, long maxAgeSec,
                             std::string& note)
{
   note.clear();
   std::ifstream in(path);
   if (!in) return false;             // no snapshot: silent fresh start
   unlink(path.c_str());              // a snapshot is good for one restart only

// One line at a time (see SaveState). The line buffer is reused.
//
   std::string line;
   auto next = [&](json& j) -> bool
      {if (!std::getline(in, line)) return false;
       j = json::parse(line, nullptr, false);
       if (!j.is_object()) j = json();   // a damaged line: the caller rejects it
       return true;
      };

   json h;
   if (!next(h) || !h.is_object())
      {note = "state file is not valid JSON; starting fresh";
       return false;}

   int version = h.value("version", -1);
   if (version != kStateVersion)
      {note = "state file has format version " + std::to_string(version)
            + " (expected " + std::to_string(kStateVersion)
            + "); starting fresh";
       return false;}

   // Also the fallback age for an entry written before it carried its own
   // last-seen stamp: the snapshot cannot be newer than when it was written.
   const time_t saved = (time_t)h.value("saved", (int64_t)0);

   int64_t age = (int64_t)time(nullptr) - (int64_t)saved;
   if (age < 0 || age > maxAgeSec)
      {note = "state snapshot is " + std::to_string(age) + "s old (limit "
            + std::to_string(maxAgeSec) + "s); starting fresh";
       return false;}

   try
      {const json& jst = h.at("stats");
#define X(fld) stats.fld = jst.value(#fld, (uint64_t)0);
       XRDMON_STATS_FIELDS(X)
#undef X

       if (auto it = h.find("gsprev"); it != h.end())
          gsPrev = it->get<std::unordered_map<std::string, uint64_t>>();
       h = json();                        // the header is not needed any more

       Server* srvP = nullptr;            // the incarnation of the entry lines
       uint64_t nServers = 0, nEntries = 0, nUsers = 0, nFiles = 0;
       bool complete = false;

       for (json e; next(e); )
          {if (complete) throw std::runtime_error("text after the end line");
           const std::string kind = e.is_object()
                                  ? e.value("kind", std::string())
                                  : std::string();

           if (kind == "end")
              {if (e.value("servers", (uint64_t)0) != nServers
               ||  e.value("entries", (uint64_t)0) != nEntries)
                  throw std::runtime_error("the counts of the end line do not "
                                           "agree with the file");
               complete = true;
               continue;
              }

           if (kind == "server")
              {std::string key = e.at("key").get<std::string>();
               // A state file of an older collector has an IPv4 sender as
               // an IPv4-mapped address (see XrdMonSenderName).
               if (key.rfind("::ffff:", 0) == 0
               &&  key.find('.') != std::string::npos) key.erase(0, 7);
               Server& srv  = servers[key];
               srvP = &srv;
               nServers++;
               srv.sID      = e.value("sid", (int64_t)0);
               // The map key is "<src>|<stod>".
               srv.stod     = (int32_t)atol(key.c_str() + key.rfind('|') + 1);
               if (auto ps = e.find("pseq"); ps != e.end() && ps->is_object())
                  {srv.lastPseq =
                       ps->get<std::unordered_map<std::string, int>>();
                   // An older collector had other keys for two sequences
                   for (const auto& kv : {std::pair<const char*, const char*>
                                          {"main", kSeqShared}, {"g:tcp", "g:tcpmon"}})
                       {auto old = srv.lastPseq.find(kv.first);
                        if (old == srv.lastPseq.end()) continue;
                        srv.lastPseq.emplace(kv.second, old->second);
                        srv.lastPseq.erase(old);
                       }
                  }
               srv.lastSeen = (time_t)e.value("seen", (int64_t)0);
               // A restored offset still describes this collector and this
               // server incarnation, so it is usable before the first new
               // window arrives. Restart its window here, as the file TTL
               // clock is restarted below.
               if (auto co = e.find("clkoff"); co != e.end())
                  {srv.clkOff = co->get<int32_t>(); srv.clkAt = Now();}
               srv.resolved = e.value("resolved", false);
               srv.resolvedHost = e.value("rhost", std::string());
               srv.identRaw     = e.value("identraw", std::string());
               if (auto it = e.find("ident"); it != e.end())
                  {srv.ident.site = it->value("site", std::string());
                   srv.ident.host = it->value("host", std::string());
                   srv.ident.inst = it->value("inst", std::string());
                   srv.ident.pgm  = it->value("pgm",  std::string());
                   srv.ident.ver  = it->value("ver",  std::string());
                   srv.ident.user = it->value("user", std::string());
                   srv.ident.port = it->value("port", 0);
                  }
               // Label from the restored identity now: an incarnation that is
               // reaped before its next packet would otherwise be published
               // under an empty server label, and one that does get a packet
               // would be labelled by ServerFor anyway.
               LabelServer(srv, key.substr(0, key.rfind('|')));
               continue;
              }

           // All the other kinds are entries of the last server line.
           if (!srvP) throw std::runtime_error("an entry before its server");
           Server& srv = *srvP;
           nEntries++;

           if (kind == "user")
              {UserInfo u;
               u.raw        = e.value("raw",    std::string());
               u.user       = e.value("user",   std::string());
               u.prot       = e.value("prot",   std::string());
               u.host       = e.value("host",   std::string());
               u.addr       = e.value("addr",   std::string());
               u.authHost   = e.value("ahost",  std::string());
               u.dn         = e.value("dn",     std::string());
               u.authMethod = e.value("auth",   std::string());
               u.vo         = e.value("vo",     std::string());
               u.role       = e.value("role",   std::string());
               u.groups     = e.value("groups", std::string());
               u.org        = e.value("org",    std::string());
               u.monInfo    = e.value("minfo",  std::string());
               u.clientVer  = e.value("cver",   std::string());
               u.appName    = e.value("app",    std::string());
               u.appInfo    = e.value("info",   std::string());
               u.site       = e.value("site",   std::string());
               u.ipVersion  = e.value("ipv",    0);
               u.connT      = (time_t)e.value("conn", (int64_t)0);
               u.disc       = e.value("disc",  false);
               if (!u.disc) srv.sessions++;

               // Verbatim, not Now(). A session's idle clock is a fact about
               // a client that a restart does not change, so the TTL
               // continues rather than granting everything a fresh full age
               // -- which is what let a restored population survive
               // indefinitely across restarts. This is deliberately the
               // opposite of the open-file path below, where lastSeen *is*
               // reset: a file's TTL detects a lost close by the absence of
               // xfr refreshes, and the restart is itself what interrupts
               // them.
               u.lastSeen   = (time_t)e.value("ls", (int64_t)saved);
               if (auto sn = e.find("session"); sn != e.end())
                  {u.sFiles      = sn->value("files", 0u);
                   u.sReads      = sn->value("rds",   0u);
                   u.sWrites     = sn->value("wrs",   0u);
                   u.sErrors     = sn->value("errs",  0u);
                   u.sReadBytes  = sn->value("rb",  (int64_t)0);
                   u.sReadvBytes = sn->value("rvb", (int64_t)0);
                   u.sWriteBytes = sn->value("wb",  (int64_t)0);
                   u.sLogin      = sn->value("login", 0);
                   u.sFirst      = sn->value("first", 0.0);
                   u.sLast       = sn->value("last",  0.0);
                   if (auto fr = sn->find("recent"); fr != sn->end())
                      for (const auto& f : *fr)
                          u.sRecent.push_back(
                             {f.value("lfn", std::string()),
                              f.value("b", (int64_t)0),
                              f.value("w", false)});
                  }
               uint32_t k32 = e.at("id").get<uint32_t>();
               std::size_t w = bytesOf(u);
               lruPut(&srv, Dict::Users, srv.users, k32, k32, std::string(),
                      std::move(u), w);
               nUsers++;
              }
           else if (kind == "file")
              {OpenFile f;
               f.lfn   = e.value("lfn", std::string());
               f.user  = e.value("user", 0u);
               f.fsz   = e.value("fsz", (int64_t)0);
               f.tOpen = e.value("topen", 0.0);
               f.lastSeen = Now();   // restart the TTL clock
               f.rw    = e.value("rw", false);
               uint32_t k32 = e.at("id").get<uint32_t>();
               // Rebuild the per-user open-file index so a later
               // disconnect can sweep the entry.
               if (f.user) srv.userFiles[f.user].insert(k32);
               std::size_t w = bytesOf(f);
               lruPut(&srv, Dict::Files, srv.files, k32, k32, std::string(),
                      std::move(f), w);
               nFiles++;
              }
           else if (kind == "path")
              {// Only DecodeTStream reads the paths (see DecodeMap).
               if (!traces) continue;
               StringEntry s;
               s.val = e.at("val").get<std::string>();
               uint32_t k32 = e.at("id").get<uint32_t>();
               std::size_t w = bytesOf(s, std::string());
               lruPut(&srv, Dict::Paths, srv.paths, k32, k32, std::string(),
                      std::move(s), w);
              }
           else if (kind == "info")
              {StringEntry s;
               s.val = e.at("val").get<std::string>();
               const std::string ikey = e.at("key").get<std::string>();
               std::size_t w = bytesOf(s, ikey);
               lruPut(&srv, Dict::Infos, srv.infos, ikey, 0, ikey,
                      std::move(s), w);
              }
           else if (kind == "token")
              {TokenInfo t;
               t.subject  = e.value("sub",    std::string());
               t.username = e.value("name",   std::string());
               t.vo       = e.value("vo",     std::string());
               t.role     = e.value("role",   std::string());
               t.groups   = e.value("groups", std::string());
               uint32_t k32 = e.at("id").get<uint32_t>();
               std::size_t w = bytesOf(t);
               lruPut(&srv, Dict::Tokens, srv.tokens, k32, k32,
                      std::string(), std::move(t), w);
              }
           else if (kind == "activity")
              {UserActivity a;
               a.experiment = e.value("exp", 0);
               a.activity   = e.value("act", 0);
               uint32_t k32 = e.at("id").get<uint32_t>();
               std::size_t w = bytesOf(a);
               lruPut(&srv, Dict::Activity, srv.activity, k32, k32,
                      std::string(), std::move(a), w);
              }
           else throw std::runtime_error("a line that is not valid");
          }

       if (!complete)
          throw std::runtime_error("the file is not complete: it has no end "
                                   "line");

       // Publish the restored population now rather than waiting for the first
       // packet: after a collector restart the snapshot is all we know, and it
       // is what the site is reporting.
       ServerGauges();
       for (const auto& [key, s] : servers)
           ServerInfo(s, key.substr(0, key.rfind(':')), true);

       note = "restored " + std::to_string(servers.size())
            + " server incarnation(s), " + std::to_string(nUsers)
            + " user(s), " + std::to_string(nFiles)
            + " open file(s) from a " + std::to_string(age)
            + "s old snapshot";
       return true;
      }
   catch (const std::exception& e)
      {// A partial restore would leave dangling LRU accounting: start fresh.
       servers.clear();
       gsPrev.clear();
       lru.clear();
       lruCount = 0;
       lruBytes = 0;
       for (auto& k : kindCount) k = 0;
       stats = Stats{};
       note = std::string("state file could not be decoded (") + e.what()
            + "); starting fresh";
       return false;
      }
}

/******************************************************************************/
/*                             P r o c e s s                                  */
/******************************************************************************/

namespace
{
// Defined with DecodeGStream below; also needed here for the provider label.
const char* gsProvider(unsigned char t);

// Stream label for packets_total and malformed_packets_total: the stream code of the
// header, which the monitoring reference also calls the record type. Bounded
// cardinality: anything but the known codes collapses into "unknown".
const char* streamOf(unsigned char code)
{
   switch(code)
         {case XROOTD_MON_MAPUSER: return "u";
          case XROOTD_MON_MAPPATH: return "d";
          case XROOTD_MON_MAPINFO: return "i";
          case XROOTD_MON_MAPTOKN: return "T";
          case XROOTD_MON_MAPUEAC: return "U";
          case XROOTD_MON_MAPIDNT: return "=";
          case XROOTD_MON_MAPXFER: return "x";
          case XROOTD_MON_MAPPURG: return "p";
          case XROOTD_MON_MAPFSTA: return "f";
          case XROOTD_MON_MAPTRCE: return "t";
          case XROOTD_MON_MAPGSTA: return "g";
          case XROOTD_MON_MAPREDR: return "r";
          default:                 return "unknown";
         }
}
}

void XrdMonDecode::CountPacket(const Server& srv, const char* stream,
                               const char* provider)
{
   if (metrics)
      metrics->counterSeries("packets_total",
           "monitor packets received, by stream code; a g-stream packet has "
           "its provider",
           {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer},
            {"stream", stream}, {"provider", provider}}) += 1;
}

void XrdMonDecode::CountLost(const Server& srv, const char* sequence,
                             const char* provider, int gap)
{
   stats.lost += gap;
   if (metrics)
      metrics->counterSeries("packets_lost_total",
           "estimated lost packets (pseq gaps), by packet sequence: f, g "
           "(one for each provider), and map+r+t, which the map messages, "
           "the r-stream and the t-stream share",
           {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer},
            {"sequence", sequence}, {"provider", provider}}) += gap;
}

void XrdMonDecode::Malformed(const std::string& src, unsigned char code,
                             const char* reason, const Server* srv)
{
   stats.malformed++;

// A header too short to carry a stod has no incarnation to attribute to. Fall
// back to what an unidentified server is labelled anyway (unknown cluster, bare
// source IP), so the series merges with the identified one instead of forking.
//
   const std::string cluster = srv ? srv->mtrCluster : kClusterUnknown;
   const std::string name    = srv ? srv->mtrServer
                                   : publicFor(src.substr(0, src.rfind(':')));
   if (metrics)
      {metrics->counterSeries("malformed_packets_total",
           "structurally invalid monitor packets by stream and reason",
           {{"cluster", cluster}, {"server", name}, {"stream", streamOf(code)},
            {"reason", reason}}) += 1;
       // No server entry owns this series, so ReapServers() removes it. The
       // family holds no more series than its cardinality cap, so the list
       // needs no more entries.
       if (!srv && serverTTL
       &&  (strangers.size() < XrdMetrics::kDynamicSeriesCap
            || strangers.count(name)))
          strangers[name] = Now();
      }

   // Under --debug, surface why the packet was rejected so the malformed_packets_total
   // tick can be traced back to a source and category (mirrors the unhandled-
   // stream dump in Process).
   if (dumpRaw && raw)
      {json j = {{"server", name}, {"stream", streamOf(code)},
                 {"reason", reason}, {"note", "malformed packet"}};
       raw(XrdMonDump(j));
      }
}

bool XrdMonDecode::Process(const std::string& src, const char* buff, int blen)
{
   const unsigned char* p = (const unsigned char*)buff;

   stats.packets++;

// A g-stream configured with `xrootd.mongstream ... send json` (or `cgi`) emits
// newline-delimited text, not the binary XrdXrootdMon protocol. It leads with a
// '{' (JSON) where a binary packet would carry a stream code byte, so route it
// to the text g-stream decoder rather than misreading the header as bad_plen.
//
   if (blen > 0 && p[0] == '{') {DecodeGStreamJson(src, buff, blen); return true;}

// Every packet starts with an 8-byte XrdXrootdMonHeader.
//
   if (blen < 8)
      {Malformed(src, blen >= 1 ? p[0] : 0, "short_packet"); return false;}

   unsigned char code = p[0];
   int           plen = rd16(p + 2);
   int32_t       stod = ri32(p + 4);

   if (plen < 8 || plen > blen) {Malformed(src, code, "bad_plen"); return false;}

   Server& srv = ServerFor(src, stod);

// Count the packet by its stream code, and estimate the lost packets from
// the header pseq (wrapping at 256). A stream code does not have its own
// packet sequence: the f-stream and each g-stream provider have their own
// counters, while the map messages, the r-stream and the t-stream share one
// counter for each destination; see XrdXrootdMonFile::Flush and
// XrdXrootdGSReal vs XrdXrootdMonitor::Send. So a gap belongs to a packet
// sequence, which is the label of packets_lost_total. A forward gap within a
// sequence means lost packets; a small backward step is reordering (UDP) and
// is ignored.
//
   unsigned char pseq = p[1];
   {const char* provider = "";
    const char* sequence = kSeqShared;
    std::string seqKey   = kSeqShared;
    if (code == XROOTD_MON_MAPFSTA) {sequence = "f"; seqKey = "f";}
       else if (code == XROOTD_MON_MAPGSTA)
       {provider = (plen >= 24 ? gsProvider(p[16]) : "unknown");
        sequence = "g";
        seqKey   = std::string("g:") + provider;   // one for each provider
       }
    CountPacket(srv, streamOf(code), provider);
    auto it = srv.lastPseq.find(seqKey);
    if (it == srv.lastPseq.end()) srv.lastPseq.emplace(seqKey, pseq);
       else
       {int gap = ((int)pseq - ((it->second + 1) & 0xff)) & 0xff;
        if (gap > 0 && gap < 128) CountLost(srv, sequence, provider, gap);
        it->second = pseq;
       }
   }

   switch(code)
         {case XROOTD_MON_MAPUSER:
          case XROOTD_MON_MAPPATH:
          case XROOTD_MON_MAPINFO:
          case XROOTD_MON_MAPTOKN:
          case XROOTD_MON_MAPUEAC:
               // XrdXrootdMonMap: header(8) + dictid(4) + info[]
               if (plen < 12) {Malformed(src, code, "short_packet", &srv); return false;}
               {uint32_t dictid = rd32(p + 8);
                DecodeMap(code, srv, dictid, (const char*)(p + 12), plen - 12);
               }
               break;

          case XROOTD_MON_MAPIDNT:
               // Server self-identification: header(8) + dictid(4, =0) + info[]
               if (plen < 12) {Malformed(src, code, "short_packet", &srv); return false;}
               DecodeIdent(src, stod, srv, (const char*)(p + 12), plen - 12);
               break;

          case XROOTD_MON_MAPXFER:
          case XROOTD_MON_MAPPURG:
               // FRM stage/migrate ('x') and purge ('p'): map record with
               // dictid 0 and info "<who>\n<path>[\n&cgi]".
               if (plen < 12) {Malformed(src, code, "short_packet", &srv); return false;}
               DecodeFrm(src, stod, srv, code, (const char*)(p + 12), plen - 12);
               break;

          case XROOTD_MON_MAPFSTA:
               DecodeFStream(src, stod, srv, p + 8, plen - 8);
               break;

          case XROOTD_MON_MAPTRCE:
               DecodeTStream(src, stod, srv, p + 8, plen - 8);
               break;

          case XROOTD_MON_MAPGSTA:
               DecodeGStream(src, stod, srv, p, plen);
               break;

          case XROOTD_MON_MAPREDR:
               DecodeRStream(src, stod, srv, p, plen);
               break;

          default:
               stats.unknown++;
               if (dumpRaw && raw)
                  {json j = {{"code", std::string(1, (char)code)},
                             {"server", src}, {"stod", stod},
                             {"len", plen}, {"note", "unhandled stream"}};
                   raw(XrdMonDump(j));
                  }
               break;
         }

   // Insertions enforce the budget inline (lruPut), so nothing to do here.
   return true;
}

/******************************************************************************/
/*                        L R U   b o o k k e e p i n g                       */
/******************************************************************************/

namespace
{
// Fixed per-entry overhead charged on top of held strings: an approximation of
// the unordered_map node plus the LRU list node plus the value struct. Exact
// allocator behaviour is unknowable here; this only needs to be a stable,
// representative weight so the budget tracks real growth.
//
constexpr std::size_t kEntryOverhead = 96;
}

std::size_t XrdMonDecode::bytesOf(const UserInfo& u)
{
   std::size_t recent = 0;
   for (const auto& f : u.sRecent) recent += sizeof(f) + f.lfn.size();
   return kEntryOverhead + u.raw.size() + u.user.size() + u.prot.size()
        + u.host.size() + u.addr.size() + u.authHost.size() + u.dn.size()
        + u.authMethod.size() + u.vo.size() + u.org.size() + u.monInfo.size()
        + u.role.size() + u.groups.size() + u.clientVer.size()
        + u.appName.size() + u.appInfo.size() + u.site.size() + recent;
}

std::size_t XrdMonDecode::bytesOf(const OpenFile& f)
{  return kEntryOverhead + f.lfn.size(); }

std::size_t XrdMonDecode::bytesOf(const TokenInfo& t)
{
   return kEntryOverhead + t.subject.size() + t.username.size() + t.vo.size()
        + t.role.size() + t.groups.size();
}

std::size_t XrdMonDecode::bytesOf(const UserActivity&)
{  return kEntryOverhead; }

std::size_t XrdMonDecode::bytesOf(const StringEntry& s, const std::string& key)
{  return kEntryOverhead + s.val.size() + key.size(); }

// Remove a file from the open files of its session. An empty set is erased, so
// that userFiles has an element only for a session with open files.
//
void XrdMonDecode::UnlinkFile(Server& srv, uint32_t userID, uint32_t fileID)
{
   if (!userID) return;
   auto it = srv.userFiles.find(userID);
   if (it == srv.userFiles.end()) return;
   it->second.erase(fileID);
   if (it->second.empty()) srv.userFiles.erase(it);
}

// Drop the 'i', 'T' and 'U' entries of a session whose user entry goes away.
// They are reachable only through that entry: the 'i' entry by the user name,
// the other two by the user dictid.
//
void XrdMonDecode::DropUserMaps(Server& srv, uint32_t userID,
                                const std::string& name)
{
   if (auto it = srv.infos.find(name); it != srv.infos.end())
      {LruDrop(it->second.lru); srv.infos.erase(it);}
   if (auto it = srv.tokens.find(userID); it != srv.tokens.end())
      {LruDrop(it->second.lru); srv.tokens.erase(it);}
   if (auto it = srv.activity.find(userID); it != srv.activity.end())
      {LruDrop(it->second.lru); srv.activity.erase(it);}
}

// Drop the current least-recently-used entry: erase it from its owning map and
// unlink its node. The node is copied out first so its (Infos) string key
// survives the map erase. A user entry takes the other maps of its session
// along; their nodes are never the front one, which is the user's.
//
void XrdMonDecode::EvictFront()
{
   LruNode n = lru.front();
   lruBytes -= n.bytes;
   switch(n.dict)
         {case Dict::Users:
               {auto it = n.srv->users.find(n.ikey);
                if (it != n.srv->users.end())
                   {if (!it->second.disc && n.srv->sessions) n.srv->sessions--;
                    DropUserMaps(*n.srv, n.ikey, it->second.raw);
                    n.srv->users.erase(it);
                   }
               }
               break;
          case Dict::Files:
               {auto it = n.srv->files.find(n.ikey);
                if (it != n.srv->files.end())
                   {UnlinkFile(*n.srv, it->second.user, n.ikey);
                    n.srv->files.erase(it);
                   }
               }
               break;
          case Dict::Paths:    n.srv->paths.erase(n.ikey);    break;
          case Dict::Infos:    n.srv->infos.erase(n.skey);    break;
          case Dict::Tokens:   n.srv->tokens.erase(n.ikey);   break;
          case Dict::Activity: n.srv->activity.erase(n.ikey); break;
         }
   lru.pop_front();
   --lruCount;
   --kindCount[(unsigned)n.dict];
   stats.evicted++;
}

// Evict least-recently-used entries until both the byte budget and the optional
// entry-count cap are satisfied. The byte budget evicts down to a low-water mark
// (15/16 of the budget) to avoid evicting on every subsequent insertion.
//
void XrdMonDecode::EnforceBudget()
{
   std::size_t low = maxBytes - maxBytes/16;
   while (!lru.empty()
       && ((maxBytes   && lruBytes  > low)
        || (maxEntries && lruCount  > maxEntries)))
        EvictFront();
}

/******************************************************************************/
/*                  R S S   c o n t r o l   l o o p                           */
/******************************************************************************/

namespace
{
// Control period. Not chosen for the cost of the sample -- reading
// /proc/self/statm is a few microseconds -- but to couple the sample to the
// trim. Integrating against an RSS reading that predates the last release
// would wind the budget down two or three times for one error.
//
constexpr long kMemTickSecs = 15;

// Absolute floor on the charged state budget. Below roughly this much the
// collector stops doing its job: every close becomes an orphan and documents
// lose their identity, which converts a memory problem into a correctness one.
//
constexpr std::size_t kStateFloorBytes = 8u << 20;

// How long to stay quiet between warnings about being stuck at the floor.
constexpr long kFloorWarnSecs = 300;

// Most user entries one ReapServers pass may expire. The sweep runs on the
// serializer thread, between batches of packet decoding, so a first pass with
// a day's worth of spent sessions to erase would stall decode for as long as
// it took. The remainder goes on the next pass a minute later.
//
constexpr uint64_t kUserSweepMax = 100000;

// Top of the target band, as a shift of the cap: the loop climbs below
// maxRss - maxRss/8 and holds between there and the cap. The old deadband was
// maxRss/16, which left the process content at 94% of a limit it samples only
// every 15s. An eighth is what the proportional-decrease path needs to work in
// before RSS actually crosses the cap.
//
constexpr unsigned kBandShift = 3;

// Worst plausible real bytes per charged byte. bytesOf() counts held strings
// plus a flat 96 and charges nothing for map nodes, bucket arrays, Server or
// gsPrev, which is where the documented 4-8x comes from. Nothing here assumes
// the ratio *is* 8; assuming it is at most 8 is what makes a single grant of
// headroom/8 unable to overshoot the band even in the worst case.
//
constexpr std::size_t kChargedWorst = 8;
}

void XrdMonDecode::SetMaxRss(std::size_t n)
{
   maxRss = n;
   if (!n) {rssCeil = rssBand = rssFloor = maxBytes = 0; return;} // 0 = unbounded

// The ceiling is a pure sanity bound, not the operative limit -- the loop is.
// It is maxRss because a charged byte is always strictly cheaper than a real
// one, so a charged budget of maxRss can never itself be what pushes RSS over.
// It used to be maxRss/8, a guess at the charged-to-real ratio installed as a
// hard ceiling: since the budget also *started* there, the climb branch's
// maxBytes < rssCeil test was false from the first tick and the loop could only
// ever descend. A 4G cap therefore pinned the budget at 512M forever and left
// most of the allowance unreachable.
//
   rssCeil  = n;
   rssBand  = n - (n >> kBandShift);
   rssFloor = std::min(std::max(kStateFloorBytes, n/128), n >> kBandShift);

// The old ceiling is exactly right as a *starting* point -- it is the
// conservative ratio guess -- and starting there costs at most a minute of
// under-use, where starting at rssCeil would let the state run to the cap
// before the first sample ever looked.
//
   maxBytes = std::max(rssFloor, n >> kBandShift);
}

// One step of the loop: additive-increase, proportional-decrease over the
// existing eviction path. Fast down, slow up, because memory pressure is
// urgent and recovery is not.
//
void XrdMonDecode::MemoryTick(time_t now)
{
   if (!maxRss || !memHooks.rss)         return;   // loop disabled
   if (now - lastMemTick < kMemTickSecs) return;
   lastMemTick = now;

   std::size_t rss = memHooks.rss();
   if (!rss) return;                               // unreadable: hold station

   if (rss > maxRss)
      {std::size_t over = rss - maxRss;

// Ask whoever holds memory this object cannot evict to hand it back on this
// tick (see TakeMemoryRelease). Raised before anything is evicted, because the
// output accumulators can be several times the correlation state and giving
// them up costs a POST, where evicting costs correlation.
//
       memRelease = true;

// Every charged byte released frees at least four real ones, since bytesOf()
// counts held strings plus a flat constant and charges nothing for the map
// nodes, bucket arrays, Server structs or gsPrev. Shrinking by over/4
// therefore targets the actual overage: unity gain in the quantity being
// controlled rather than in the proxy. The true ratio can be 8, so this is
// under-damped by at most 2x and converges over a few ticks instead of
// slamming to the floor on the first one.
//
       std::size_t step = std::max(over/4, rssFloor/16);

// Shrink from what the state actually holds, not from the nominal budget: a
// budget already below lruBytes can release nothing, so winding it down there
// is integrator windup that only delays recovery.
//
       std::size_t held = std::min(maxBytes, lruBytes);
       maxBytes = std::max(held > step ? held - step : rssFloor, rssFloor);

       std::uint64_t before = stats.evicted;
       EnforceBudget();
       if (memHooks.release) memHooks.release();

// Over the cap, at the floor, and eviction found nothing left to take. The
// memory is somewhere this loop does not own, and saying so is the whole point
// of having a floor rather than evicting until the state is gone.
//
       if (maxBytes <= rssFloor && stats.evicted == before)
          {stats.memFloored++;
           if (now - lastFloorWarn >= kFloorWarnSecs)
              {lastFloorWarn = now;
               fprintf(stderr, "xrdmoncollect: resident memory %lluM exceeds the "
                       "%lluM cap with the correlation state already at its "
                       "%lluM floor; the memory is not in the correlation "
                       "state, and the output buffers have already been asked "
                       "to release theirs (check the sink queues, the disk "
                       "cache, and the container's own memory limit)\n",
                       (unsigned long long)(rss      >> 20),
                       (unsigned long long)(maxRss   >> 20),
                       (unsigned long long)(rssFloor >> 20));
              }
          }
      }
      else if (rss < rssBand && maxBytes < rssCeil)
      {
// Grant a fraction of the *real* headroom, converted at the worst plausible
// charged-to-real ratio. This is the whole point of the rewrite: the loop
// steers by what it measures instead of by a constant, so it settles in the
// band whether the true ratio for this workload is 3 or 30.
//
// head/kChargedWorst cannot overshoot. At the pessimistic end of the ratio
// range one charged byte costs eight real ones, so this grant turns into at
// most `head` real bytes -- one tick can close the gap to the band but never
// jump past it. At the optimistic end it takes a few ticks, which is the
// intended fast-down/slow-up asymmetry. rssFloor/16 keeps it making progress
// once head has shrunk to almost nothing.
//
       std::size_t head = rssBand - rss;
       std::size_t step = std::max(head/kChargedWorst, rssFloor/16);

// Anti-windup, and the safety property that makes the whole scheme sound under
// a hard cgroup limit. A budget far above what the state holds is not a
// constraint at all, and raising it further only builds an allowance the next
// burst can fill between two 15s samples -- which is how a process gets killed
// between ticks. Climbing from `held` instead means the budget is a record of
// demand that has already been carried at a safe RSS, never a speculative one.
// The descend path computes from the same quantity, for the same reason.
//
       std::size_t held = std::min<std::size_t>(maxBytes, lruBytes);
       maxBytes = std::min(rssCeil, std::max<std::size_t>(maxBytes, held + step));
      }
      // Otherwise RSS is inside [rssBand, maxRss]: hold station.
}

/******************************************************************************/
/*                           D r o p S e r v e r                              */
/******************************************************************************/

// Drop one server incarnation with all its state. The caller counts the reason
// and calls ServerGauges() when it is done.
//
XrdMonDecode::ServerIt XrdMonDecode::DropServer(ServerIt it)
{
   Server& s = it->second;

   // Unlink every entry's LRU node and uncharge its bytes before the maps
   // (and the Server) are destroyed.
   auto purge = [&](auto& m)
      {for (auto& kv : m) LruDrop(kv.second.lru);};
   purge(s.users); purge(s.files); purge(s.paths);
   purge(s.infos); purge(s.tokens); purge(s.activity);

   // gsPrev is keyed by sender (not by incarnation), so only drop its
   // counter baselines when no other live incarnation shares this sender;
   // otherwise that live series would lose one interval re-establishing it.
   std::string pre = it->first.substr(0, it->first.rfind('|')) + '|';
   bool shared = false;
   for (auto& kv : servers)
       if (&kv.second != &s && kv.first.compare(0, pre.size(), pre) == 0)
          {shared = true; break;}
   if (!shared)
      {for (auto g = gsPrev.begin(); g != gsPrev.end(); )
           {if (g->first.compare(0, pre.size(), pre) == 0) g = gsPrev.erase(g);
               else ++g;
           }
      }

// The series of the server. Another incarnation with the same labels is the
// same server, which started again: its series stay, and it publishes its own
// gauges and identity over the ones of this incarnation. Without one, the
// server is gone, and all its series go with it. Read the labels off `s`
// while it is still alive: it is erased just below.
//
   if (metrics)
      {auto other = servers.end();
       for (auto o = servers.begin(); o != servers.end(); ++o)
           if (&o->second != &s && o->second.mtrServer  == s.mtrServer
                                && o->second.mtrCluster == s.mtrCluster)
              {if (other == servers.end() || o->second.stod > other->second.stod)
                  other = o;
              }
       if (other == servers.end())
          RemoveServerSeries(s.mtrCluster, s.mtrServer, &s);
          else if (!shared)
          {ServerInfo(s, pre.substr(0, pre.rfind(':')), false);
           LiveGauges(other->second);
           if (!other->second.ident.host.empty())
              {const std::string osrc =
                     other->first.substr(0, other->first.rfind('|'));
               ServerInfo(other->second, osrc.substr(0, osrc.rfind(':')), true);
              }
          }
      }

   return servers.erase(it);
}

/******************************************************************************/
/*                         N o t e S e r v e r I d                            */
/******************************************************************************/

// Record the server id of an incarnation. The id is a hash of the site, host,
// port, instance and program names, so it stays the same when the server
// starts again, while the start time (stod) and usually the source port change.
// A dictid has a meaning in one incarnation only, and a server that stops sends
// no close and no isDisc records. So an older incarnation with the same id
// and the same source address is dead with all its state, and the server TTL
// would be the only other thing that removes it.
//
// This runs for each packet that has the id, so the usual case, an id that is
// already known, is one comparison.
//
void XrdMonDecode::NoteServerId(const std::string& src, Server& srv,
                                int64_t sid)
{
   sid &= XROOTD_MON_SIDMASK;
   if (!sid || sid == srv.sID) return;
   srv.sID = sid;

   const std::string pre = src.substr(0, src.rfind(':') + 1);   // "<ip>:"
   bool dropped = false;
   for (auto it = servers.begin(); it != servers.end(); )
       {const Server& s = it->second;
        if (&s == &srv || s.sID != sid || s.stod >= srv.stod
        ||  it->first.compare(0, pre.size(), pre) != 0) {++it; continue;}
        it = DropServer(it);
        stats.superseded++;
        dropped = true;
       }
   if (!dropped) return;

// DropServer parks the gauges of a sender that has no other incarnation. The
// old and the new incarnation usually have the same labels, so publish the
// state of the new one again.
//
   LiveGauges(srv);
   if (!srv.ident.host.empty())
      ServerInfo(srv, pre.substr(0, pre.size() - 1), true);
   ServerGauges();
}

/******************************************************************************/
/*                            S w e e p A p p s                               */
/******************************************************************************/

// Remove the series of the client programs which got no data since the last
// sweep. A sweep each appTTL seconds keeps a series for one to two times
// appTTL after its last data. The first call only starts the period.
//
void XrdMonDecode::SweepApps(time_t now)
{
   if (!metrics || !appTTL) return;
   if (!lastAppSweep) {lastAppSweep = now; return;}
   if (now - lastAppSweep < appTTL) return;
   lastAppSweep = now;

   const std::size_t n = metrics->sweepSeries("app_io_bytes_total");
   if (n) metrics->counterSeries("expired_series_total",
                   "series removed because they got no more data, by metric",
                   {{"metric", "app_io_bytes_total"}}) += n;
}

/******************************************************************************/
/*                          R e a p S e r v e r s                             */
/******************************************************************************/

void XrdMonDecode::ReapServers(time_t now)
{
   SweepApps(now);

// Expire open-file entries whose close was never seen. Gated per incarnation
// on sawXfr: with "xfr" reporting a live operation refreshes its entry every
// interval, so an entry untouched for fileTTL seconds is a leaked open (its
// close packet was lost), not a long-running operation. Without that gate a
// long operation on a server that does not report isXfr records would be dropped.
//
   if (fileTTL)
      for (auto& [key, s] : servers)
          {if (!s.sawXfr) continue;
           uint64_t n = 0;
           for (auto fit = s.files.begin(); fit != s.files.end(); )
               {if (fit->second.lastSeen
                &&  now - fit->second.lastSeen > fileTTL)
                   {UnlinkFile(s, fit->second.user, fit->first);
                    LruDrop(fit->second.lru);
                    fit = s.files.erase(fit);
                    n++;
                   } else ++fit;
               }
           if (!n) continue;
           stats.staleOpens += n;
           // Label from the cached pair, not from the map key: the key carries
           // the raw "<ip>:<port>|<stod>" and would name the same server
           // differently from every other call site.
           if (metrics)
              metrics->counterSeries("stale_opens_total",
                            "open-file entries dropped without a close "
                            "(close record lost)",
                            {{"cluster", s.mtrCluster}, {"server", s.mtrServer}})
                      += n;
           LiveGauges(s);
          }

// Expire user entries. Two expiries, because the two ways a session goes stale
// have opposite safety properties. A session whose disconnect was reported is
// spent, and is kept only long enough for a straggling close to resolve its
// identity against it; a server reports a session's closes before its isDisc,
// so anything later is already an anomaly. One whose disconnect was never seen
// is indistinguishable from a legitimately idle connected client, so it is
// governed separately, with a much longer age, and never taken while it still
// holds open files -- an entry mid-operation is demonstrably alive. That last
// condition also composes with the file TTL above, which sweeps a genuinely
// leaked open first and thereby makes its owner eligible here.
//
   if (userTTL || userIdleTTL)
      for (auto& [key, s] : servers)
          {uint64_t nDisc = 0, nIdle = 0;
           for (auto uit = s.users.begin(); uit != s.users.end(); )
               {const UserInfo& u = uit->second;
                bool spent = userTTL && u.disc && u.discT
                          && now - u.discT > userTTL;
                bool idle  = userIdleTTL && !u.disc && u.lastSeen
                          && now - u.lastSeen > userIdleTTL
                          && !s.userFiles.count(uit->first);
                if (!spent && !idle) {++uit; continue;}

                // Mirror EvictFront: only a session that never reported its
                // disconnect is still counted in sessions_open.
                if (!u.disc && s.sessions) s.sessions--;
                DropUserMaps(s, uit->first, u.raw);
                LruDrop(u.lru);
                uit = s.users.erase(uit);
                (spent ? nDisc : nIdle)++;

                // Bound one pass. The first sweep on a collector that has been
                // accumulating spent sessions for a day has hundreds of
                // thousands to erase, each with its strings, and this runs on
                // the thread that decodes packets. Two ordinary minutes beat
                // one long stall.
                if (nDisc + nIdle >= kUserSweepMax) break;
               }
           if (!nDisc && !nIdle) continue;
           stats.expiredUsers += nDisc + nIdle;
           // Two-valued, so the cardinality is free, and the split is what an
           // operator needs: "disconnected" climbing is the mechanism working,
           // "idle" climbing means live sessions are being taken and
           // --user-idle-ttl is too low.
           if (metrics)
              {if (nDisc)
                  metrics->counterSeries("expired_users_total", kExpiredUsersHelp,
                            {{"cluster", s.mtrCluster}, {"server", s.mtrServer},
                             {"reason", "disconnected"}}) += nDisc;
               if (nIdle)
                  metrics->counterSeries("expired_users_total", kExpiredUsersHelp,
                            {{"cluster", s.mtrCluster}, {"server", s.mtrServer},
                             {"reason", "idle"}}) += nIdle;
              }
           LiveGauges(s);
          }

   if (!serverTTL) return;

// Remove the series of the senders which have no server entry (see
// Malformed), by the same age as a server.
//
   for (auto it = strangers.begin(); it != strangers.end(); )
       {if (now - it->second <= serverTTL) {++it; continue;}
        RemoveServerSeries(kClusterUnknown, it->first, nullptr);
        it = strangers.erase(it);
       }

   bool reaped = false;
   for (auto it = servers.begin(); it != servers.end(); )
      {Server& s = it->second;
       if (!s.lastSeen || now - s.lastSeen <= serverTTL) {++it; continue;}
       it = DropServer(it);
       stats.reaped++;
       reaped = true;
      }

   if (reaped) ServerGauges();
}

/******************************************************************************/
/*                            D e c o d e M a p                               */
/******************************************************************************/

void XrdMonDecode::DecodeMap(unsigned char code, Server& srv,
                             uint32_t dictid, const char* info, int ilen)
{
   stats.records++;

// The info is "<first line>\n<extra>"; the first line is the identity/path
// descriptor. Make a bounded std::string (the buffer is not guaranteed null
// terminated up to ilen).
//
   std::string text(info, ilen > 0 ? ilen : 0);
   Scrub(text);
   std::string first = text.substr(0, text.find('\n'));

   if (code == XROOTD_MON_MAPUSER)
      {stats.mapUser++;
       UserInfo u;
       u.connT = Now();   // the map is sent at login: arrival ~ connect
       u.raw = first;
       // Descriptor: <prot>/<user>.<pid>:<sfd>@<host>
       auto slash = first.find('/');
       auto at    = first.rfind('@');
       if (slash != std::string::npos)
          {u.prot = first.substr(0, slash);
           std::string rest = first.substr(slash + 1);
           auto dot = rest.find('.');
           u.user = rest.substr(0, dot);
          }
       if (at != std::string::npos) u.host = first.substr(at + 1);
       // CGI tail (after the descriptor line): login appinfo is always present
       // (&a= &R= &x= &y= &I=); auth info (&p= &o= &r= &g=) only with "...
       // auth". cgiVal scans the whole string; the descriptor line carries no
       // "&key=". The &a= numeric client IP (added in 6.x) is preferred over
       // the descriptor @host, which may be a reverse-resolved name.
       u.addr       = cgiVal(text, "a");
       u.authHost   = cgiVal(text, "h");
       u.dn         = cgiVal(text, "n");
       u.authMethod = cgiVal(text, "p");
       u.vo         = cgiVal(text, "o");
       // Gate the auth-CGI VO once per login: only methods that can actually
       // convey one keep it (see authConveysVO). The 'T' token VO is separate.
       // The text as sent stays in u.org, for xrootd.auth.organization.
       if (!authConveysVO(u.authMethod)) {u.org = std::move(u.vo); u.vo.clear();}
       u.monInfo    = cgiVal(text, "m");
       u.role       = cgiVal(text, "r");
       u.groups     = cgiVal(text, "g");
       u.clientVer  = cgiVal(text, "R");
       u.appName    = cgiVal(text, "x");
       u.appInfo    = cgiVal(text, "y");
       u.site       = cgiVal(text, "S");
       std::string iv = cgiVal(text, "I");
       if (!iv.empty()) u.ipVersion = atoi(iv.c_str());
       // A 'u' map can be seen twice for the same dictid: any destination can
       // receive a duplicated datagram. It is never a *new* session, because
       // the server mints dictids from a process-wide monotonic counter
       // (XrdXrootdMonitor::GetDictID) and a restart makes a new incarnation,
       // so a dictid is not reused within one. Every emission path -- login,
       // post-auth via MonAuth, the late "set monitor on" (guarded on
       // !Monitor.Did, so it sends a first map rather than a repeat) and the
       // transit protocol -- takes a fresh id.
       //
       // Treating a repeat after a disconnect as a new session, which this
       // used to do, resurrected a spent one: sessions_open gained a client
       // that had already left, lruPut's wholesale replacement cleared `disc`,
       // and the real disconnect had already happened, so nothing could ever
       // mark it again. It then survived to the server TTL.
       bool fresh = true;
       if (auto old = srv.users.find(dictid); old != srv.users.end())
          {fresh  = false;
           u.disc = old->second.disc;   // a spent session stays spent
           // lruPut replaces the entry wholesale, so carry the session forward
           // explicitly: the rollup, the login time and the open-file set are
           // properties of the session, not of this copy of the map.
           u.adopt(std::move(old->second));
          }
       if (fresh) srv.sessions++;
       u.lastSeen = srv.lastSeen;   // this map record names the session
       std::size_t w = bytesOf(u);
       lruPut(&srv, Dict::Users, srv.users, dictid, dictid, std::string(),
              std::move(u), w);
       LiveGauges(srv);
      }
      else if (code == XROOTD_MON_MAPPATH)
              {stats.mapPath++;
               // info is "<who>\n<lfn>". Only the t-stream refers to this
               // dictid, so keep the lfn only when DecodeTStream reads it. The
               // close record of the t-stream drops it again.
               if (traces)
                  {auto nl = text.find('\n');
                   StringEntry e;
                   e.val = (nl == std::string::npos) ? text
                                                     : text.substr(nl + 1);
                   std::size_t w = bytesOf(e, std::string());
                   lruPut(&srv, Dict::Paths, srv.paths, dictid, dictid,
                          std::string(), std::move(e), w);
                  }
              }
      else if (code == XROOTD_MON_MAPINFO)
              {stats.mapInfo++;
               // 'i' (appinfo): "<descriptor>\n<appinfo>". The descriptor matches
               // the 'u' user descriptor, so key by it to enrich file ops.
               auto nl = text.find('\n');
               if (nl != std::string::npos)
                  {std::string ikey = text.substr(0, nl);
                   StringEntry e;
                   e.val = text.substr(nl + 1);
                   std::size_t w = bytesOf(e, ikey);
                   lruPut(&srv, Dict::Infos, srv.infos, ikey, 0, ikey,
                          std::move(e), w);
                  }
              }
      else if (code == XROOTD_MON_MAPTOKN)
              {stats.mapTokn++;
               // 'T' (token): CGI "&Uc=<dictid>&s=&n=&o=&r=&g=". The record has
               // a dictid of its own, which no other record uses. "Uc" is the
               // user dictid of the 'u' map, so key by it to join onto file
               // ops. A record without it can join nothing.
               const uint32_t user = userOf(text);
               if (user)
                  {TokenInfo t;
                   t.subject  = cgiVal(text, "s");
                   t.username = cgiVal(text, "n");
                   t.vo       = cgiVal(text, "o");
                   t.role     = cgiVal(text, "r");
                   t.groups   = cgiVal(text, "g");
                   std::size_t w = bytesOf(t);
                   lruPut(&srv, Dict::Tokens, srv.tokens, user, user,
                          std::string(), std::move(t), w);
                  }
              }
      else    {stats.mapUeac++;
               // 'U' (user experiment/activity): CGI "&Uc=<dictid>&Ec=&Ac=",
               // the SciTags experiment/activity flow labels. Keyed by "Uc",
               // as the token is.
               const uint32_t user = userOf(text);
               if (user)
                  {UserActivity a;
                   std::string ec = cgiVal(text, "Ec");
                   std::string ac = cgiVal(text, "Ac");
                   if (!ec.empty()) a.experiment = atoi(ec.c_str());
                   if (!ac.empty()) a.activity   = atoi(ac.c_str());
                   std::size_t w = bytesOf(a);
                   lruPut(&srv, Dict::Activity, srv.activity, user, user,
                          std::string(), std::move(a), w);
                  }
              }

   if (dumpRaw && raw)
      {json j = {{"code", std::string(1, (char)code)},
                 {"dictid", dictid}, {"info", first}};
       raw(XrdMonDump(j));
      }
}

/******************************************************************************/
/*                          D e c o d e I d e n t                             */
/******************************************************************************/

void XrdMonDecode::DecodeIdent(const std::string& src, int32_t stod,
                               Server& srv, const char* info, int ilen)
{
   stats.records++;
   stats.mapIdnt++;

// The = record is "=/<user>.<pid>:<sid>@<host>\n&site=&port=&inst=&pgm=
// &ver=". The first line carries the login user and host, the second a CGI tail.
//
   std::string text(info, ilen > 0 ? ilen : 0);
   Scrub(text);
   std::string first = text.substr(0, text.find('\n'));

   ServerIdent& id = srv.ident;
   auto slash = first.find('/');
   auto at    = first.rfind('@');
   if (slash != std::string::npos)
      {auto end = (at != std::string::npos) ? at : first.size();
       if (end > slash + 1) id.user = first.substr(slash + 1, end - slash - 1);
      }
   if (at != std::string::npos) id.host = first.substr(at + 1);

   id.site = cgiVal(text, "site");
   id.inst = cgiVal(text, "inst");
   id.pgm  = cgiVal(text, "pgm");
   id.ver  = cgiVal(text, "ver");
   std::string port = cgiVal(text, "port");
   if (!port.empty()) id.port = atoi(port.c_str());

// This is where a server stops being an anonymous IP. Both metric labels move
// at once — before this the series read {cluster="unknown", server="<ip>"},
// after it {cluster="eoscms", server="fst-096.cern.ch"}. The stranded series
// stop advancing, so rate()-based panels heal themselves; increase() over a
// range spanning the switch under-reports. The window is the server's
// "xrootd.monitor ... ident" interval, an hour by default.
//
   const std::string oldCluster = srv.mtrCluster, oldServer = srv.mtrServer;
   LabelServer(srv, src);
   if (oldServer != srv.mtrServer || oldCluster != srv.mtrCluster)
      RemoveServerSeries(oldCluster, oldServer, &srv);

// The first line also has the server id, as text between ':' and '@'. This is
// the first record that a server sends, so it is the earliest sign that an
// older incarnation of the same server is dead.
//
   if (auto colon = id.user.rfind(':'); colon != std::string::npos)
      {const std::string sid = id.user.substr(colon + 1);
       if (!sid.empty()
       &&  sid.find_first_not_of("0123456789") == std::string::npos)
          NoteServerId(src, srv, strtoll(sid.c_str(), nullptr, 10));
      }

   ServerGauges();
   ServerInfo(srv, src.substr(0, src.rfind(':')), true);

   if (dumpRaw && raw)
      {json j = {{"code", "="}, {"info", first}};
       raw(XrdMonDump(j));
      }

// Emit a server identification document, but only when the content changes (the
// server re-sends this every monitor "ident" interval, default hourly). All of
// the identity now lives in the resource block (service.*/server.*/xrootd.*).
//
   if (text == srv.identRaw) return;
   srv.identRaw = text;

   json j;
   otelResource(j, src, stod, srv);
   otelBegin(j, "xrootd.server_ident", (int32_t)Now(), false);
   emitDoc(j, srv);
}

/******************************************************************************/
/*                            D e c o d e F r m                               */
/******************************************************************************/

void XrdMonDecode::DecodeFrm(const std::string& src, int32_t stod, Server& srv,
                             unsigned char code, const char* info, int ilen)
{
   stats.records++;
   stats.frmEvents++;

// info is "<who>\n<path>[\n&tod=&sz=&at=&ct=&mt=&fn=]" (the CGI tail is present
// for purge records). 'x' carries stage and migrate, 'p' carries purge.
//
   std::string text(info, ilen > 0 ? ilen : 0);
   Scrub(text);
   auto nl1  = text.find('\n');
   std::string who  = text.substr(0, nl1);
   std::string rest = (nl1 == std::string::npos) ? "" : text.substr(nl1 + 1);
   auto nl2  = rest.find('\n');
   std::string path = rest.substr(0, nl2);
   std::string cgi  = (nl2 == std::string::npos) ? "" : rest.substr(nl2 + 1);

   const char* op = (code == XROOTD_MON_MAPPURG) ? "purge" : "transfer";

// Event time (and size) come from the CGI tail on purge records; parse them
// first so the envelope carries the right @timestamp/timeUnixNano.
//
   int64_t sz = -1;
   int32_t tEvt = 0;
   std::string szS, todS;
   if (!cgi.empty()) {szS = cgiVal(cgi, "sz"); todS = cgiVal(cgi, "tod");}
   if (!todS.empty()) tEvt = (int32_t)atoll(todS.c_str());

   json j;
   otelResource(j, src, stod, srv);
   otelBegin(j, "xrootd.frm", tEvt, false);
   json& a = j["attributes"];
   a["xrootd.operation.name"] = op;    // "purge" or "transfer" (stage/migrate)
   setFile(a, path);

// who is "<prot>/<user>.<pid>:<sid>@<host>". The FRM agent is the actor here,
// so it has no user dictionary entry; parse the descriptor inline.
//
   auto slash = who.find('/');
   auto at    = who.rfind('@');
   if (slash != std::string::npos)
      {a["network.protocol.name"] = who.substr(0, slash);
       std::string r = who.substr(slash + 1);
       a["user.name"] = r.substr(0, r.find('.'));
      }
   if (at != std::string::npos)
      {std::string h = who.substr(at + 1);
       if (resolveHosts && isLocalName(h) && !localHost.empty()) h = localHost;
       a["client.address"] = publicFor(h);
      }

   if (!szS.empty()) {sz = atoll(szS.c_str()); a["file.size"] = sz;}

   if (metrics)
      {metrics->counterSeries("frm_events_total", "FRM stage/purge events",
                        {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}, {"op", op}}) += 1;
       if (code == XROOTD_MON_MAPPURG && sz > 0)
          metrics->counterSeries("frm_purge_bytes_total",
                        "bytes purged by FRM", {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}}) += sz;
      }

   emitDoc(j, srv);
}

/******************************************************************************/
/*                            N o t e C l o c k                               */
/******************************************************************************/

void XrdMonDecode::NoteClock(Server& srv, int32_t tEnd)
{
   if (tEnd <= 0) return;

// A window end was stamped by the server when it flushed the packet, and is
// seen here after a delay d >= 0 (flight time, plus the receive loop's batching
// before this decode). So (tEnd - now) == offset - d is a *lower* bound on the
// true offset and the noise is one-sided: the running maximum converges on the
// offset from below, where a minimum would track the worst delay and a moving
// average would sit a whole batching interval low. The estimate is deliberately
// unbounded in magnitude -- a server years out of step is exactly the case that
// must be corrected; plausibility is enforced where the result is used, by
// clamping candidates into the session's own [incarnation start, disconnect]
// range, not by capping the offset here.
//
   const time_t now = Now();
   const long   raw = (long)tEnd - (long)now;

   if (!srv.clkAt || raw > (long)srv.clkOff || now - srv.clkAt > kClockWindow)
      {srv.clkOff = (int32_t)raw; srv.clkAt = now;}
}

/******************************************************************************/
/*                        D e c o d e F S t r e a m                           */
/******************************************************************************/

void XrdMonDecode::DecodeFStream(const std::string& src, int32_t stod,
                                 Server& srv, const unsigned char* p, int len)
{
   int     off  = 0;
   int32_t tWin = 0;   // isTime tEnd: when the packet was flushed (window end)
   int32_t tBeg = 0;   // isTime tBeg: when the first record entered the buffer
   int     nTot = 0;   // isTime nRecs[1]: number of records after the TOD
   int     kRec = 0;   // 0-based index of the current record among those

// The server appends records to its buffer in time order between tBeg (first
// record) and tWin (flush), so a record's own time can be estimated by linear
// interpolation over its position in the packet. Without this every record
// would be stamped with the flush time and any open/close pair reported in
// one window would compute a zero duration. Falls back to the window end when
// the TOD carries no usable range (foreign producers, single record).
//
// The position alone is a weak estimate when the window is long: the records
// of a few short sessions at the start of a window of 60 s would be spread
// over the 60 s. The 'u' record of a session is not in this buffer, it comes
// at once, so its arrival is the time of the login. That gives two bounds:
//
// - The first open of a session comes right after its login in the usual
//   case, so it is a fixed point: the open has the time of the login. The
//   records between two fixed points are spread between them.
// - No record of a session is before its login. This holds for a disconnect
//   without an open, too.
//
// A login counts only if it is in the window, and a fixed point only if it
// is not before the fixed point before it (a session which waited before its
// first open would move later records back). tPlan has the result for the
// records after the isTime record; it is empty without a usable window.
//
   std::vector<double> tPlan;

   auto planTimes = [&](int from)
        {tPlan.clear();
         if (tBeg <= 0 || tWin < tBeg) return;

         struct Rec {double fix = 0; double low = 0;};
         std::vector<Rec> recs;
         std::unordered_set<uint32_t> seen;
         auto loginOf = [&](uint32_t user) -> double
              {auto uit = srv.users.find(user);
               if (uit == srv.users.end() || uit->second.connT <= 0) return 0;
               const double t = toServerClock(srv, (double)uit->second.connT);
               return (t >= (double)tBeg && t <= (double)tWin) ? t : 0;
              };

         for (int o = from; o + 8 <= len; )
             {const unsigned char* r = p + o;
              const int sz = rd16(r + 2);
              if (sz < 8 || o + sz > len || r[0] == XrdXrootdMonFileHdr::isTime)
                 break;
              Rec x;
              if (r[0] == XrdXrootdMonFileHdr::isOpen
              &&  (r[1] & XrdXrootdMonFileHdr::hasLFN) && sz > 20)
                 {const uint32_t user = rd32(r + 16);
                  if (user && seen.insert(user).second)
                     {auto uit = srv.users.find(user);
                      // only the first activity of the session is at its login
                      if (uit != srv.users.end() && uit->second.sFirst <= 0)
                         x.fix = loginOf(user);
                     }
                 }
                 else if (r[0] == XrdXrootdMonFileHdr::isDisc)
                         {const uint32_t user = rd32(r + 4);
                          if (user) x.low = loginOf(user);
                         }
              recs.push_back(x);
              o += sz;
             }

         const int n = (int)recs.size();
         if (n == 0) return;
         tPlan.resize(n);

         // Spread the records between the fixed points. The window gives the
         // first and the last point.
         int    k0 = 0;
         double t0 = (double)tBeg;
         auto spread = [&](int k1, double t1)
              {for (int k = k0; k <= k1; k++)
                   tPlan[k] = (k1 == k0) ? t1
                            : t0 + (t1 - t0) * (double)(k - k0) / (double)(k1 - k0);
               k0 = k1; t0 = t1;
              };
         for (int k = 0; k < n; k++)
             if (recs[k].fix > 0 && recs[k].fix >= t0) spread(k, recs[k].fix);
         if (k0 < n - 1 || n == 1)
            {if (n == 1 && k0 == 0 && recs[0].fix <= 0) tPlan[0] = (double)tWin;
                else if (k0 < n - 1) spread(n - 1, (double)tWin);
            }

         // No record is before the login of its session, nor before the
         // record before it.
         for (int k = 0; k < n; k++)
             {if (recs[k].low > tPlan[k]) tPlan[k] = recs[k].low;
              if (k && tPlan[k] < tPlan[k-1]) tPlan[k] = tPlan[k-1];
             }
        };

   auto recTime = [&]() -> double
        {if (kRec < (int)tPlan.size()) return tPlan[kRec];
         if (tBeg <= 0 || tWin < tBeg || nTot <= 1) return (double)tWin;
         int k = kRec < nTot ? kRec : nTot - 1;
         return (double)tBeg + (double)(tWin - tBeg) * k / (nTot - 1);
        };

   while(off + 8 <= len)
        {const unsigned char* rec = p + off;
         unsigned char recType = rec[0];
         unsigned char recFlag = rec[1];
         int           recSize = rd16(rec + 2);

         if (recSize < 8 || off + recSize > len)
            {Malformed(src, XROOTD_MON_MAPFSTA, "bad_record", &srv); break;}
         stats.records++;

         if (dumpRaw && raw)
            {json j = {{"fstream_rec", (int)recType}, {"flag", (int)recFlag},
                       {"size", recSize}, {"id", rd32(rec + 4)}};
             raw(XrdMonDump(j));
            }

         switch(recType)
               {case XrdXrootdMonFileHdr::isTime:
                     // Hdr(8) + tBeg(4) + tEnd(4) + sID(8); Hdr.nRecs[1]
                     // (bytes 6-7) counts the records that follow the TOD.
                     if (recSize >= 24)
                        {tBeg    = ri32(rec + 8);
                         tWin    = ri32(rec + 12);   // tEnd
                         nTot    = rd16(rec + 6);
                         kRec    = 0;
                         NoteServerId(src, srv, ri64(rec + 16));
                         // The window end pairs the server's clock with ours.
                         NoteClock(srv, tWin);
                         planTimes(off + recSize);
                        }
                     break;

                case XrdXrootdMonFileHdr::isOpen:
                     {stats.opens++;
                      if (metrics)
                         metrics->counterSeries("io_total", kIoTotalHelp,
                                  {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}, {"op", "open"}})
                                 += 1;
                      uint32_t fileID = rd32(rec + 4);
                      OpenFile of;
                      of.fsz   = ri64(rec + 8);
                      of.tOpen = recTime();
                      of.lastSeen = Now();
                      of.rw    = (recFlag & XrdXrootdMonFileHdr::hasRW) != 0;
                      if (recFlag & XrdXrootdMonFileHdr::hasLFN && recSize > 20)
                         {of.user = rd32(rec + 16);
                          const char* l = (const char*)(rec + 20);
                          int maxL = recSize - 20;
                          of.lfn.assign(l, strnlen(l, maxL));
                          Scrub(of.lfn);
                         }
                      // Register the file under its user so a disconnect can
                      // sweep opens whose close record was lost (DropUserFiles).
                      // This needs no 'u' entry: see Server::userFiles.
                      if (of.user)
                         {srv.userFiles[of.user].insert(fileID);
                          // The open is the earliest thing reported for a file,
                          // so it is the tightest bound on the session start
                          // short of the login itself.
                          NoteActive(srv, of.user, of.tOpen);
                         }
                      std::size_t w = bytesOf(of);
                      lruPut(&srv, Dict::Files, srv.files, fileID, fileID,
                             std::string(), std::move(of), w);
                     }
                     break;

                case XrdXrootdMonFileHdr::isClose:
                     {stats.closes++;
                      uint32_t fileID = rd32(rec + 4);
                      EmitClose(src, stod, srv, fileID, recFlag, rec, recSize,
                                recTime());
                     }
                     break;

                case XrdXrootdMonFileHdr::isXfr:
                     // isXfr record (interval byte totals for an open
                     // file). Counted; drives the files_open gauge below.
                     // Also keeps a still-active open warm in the LRU so a long
                     // but a live operation is not evicted ahead of cold strays.
                     {stats.xfrs++;
                      srv.sawXfr = true;   // xfr reporting on: file TTL is safe
                      uint32_t fileID = rd32(rec + 4);
                      auto fit = srv.files.find(fileID);
                      if (fit != srv.files.end())
                         {Touch(fit->second.lru);
                          fit->second.lastSeen = Now();
                          // Covers a session whose opens predate this decoder's
                          // view (restored state, or an open record lost).
                          NoteActive(srv, fit->second.user, recTime());
                         }
                     }
                     break;

                case XrdXrootdMonFileHdr::isDisc:
                     {stats.discs++;
                      uint32_t userID = rd32(rec + 4);
                      // The server sends this record for each connection
                      // that ends. The dictid is 0 when the connection has
                      // no 'u' record: a bound stream (kXR_bind), a client
                      // that did not log in or authenticate, or "user" off.
                      // Such a record ends no session.
                      if (!userID) break;
                      EmitDisc(src, stod, srv, userID, recTime());
                      DropUserFiles(src, srv, userID);
                      // Last, because EmitDisc builds a document through
                      // otelIdentity(), which promotes the entry to
                      // most-recently-used on its way past.
                      auto uit = srv.users.find(userID);
                      if (uit != srv.users.end()) Demote(uit->second.lru);
                     }
                     break;

                case XrdXrootdMonFileHdr::isError:
                     // Terminal report for a failed/aborted operation that never
                     // produced an isClose (e.g. a failed open).
                     EmitError(src, stod, srv, recFlag, rec, recSize, recTime());
                     break;

                default:
                     break;
               }

         if (recType != XrdXrootdMonFileHdr::isTime) kRec++;
         off += recSize;
        }

// Reflect this server's live state as gauges. Computed from the correlation
// tables, so they track the opens, closes and disconnects processed in this
// packet.
//
   LiveGauges(srv);
}

/******************************************************************************/
/*                       s e s s i o n S p a n O f                            */
/******************************************************************************/

XrdMonDecode::SessionSpan
XrdMonDecode::sessionSpanOf(int32_t stod, const Server& srv, const UserInfo* u,
                            double tRec) const
{
   SessionSpan s;

// The end first, since it bounds every begin candidate. The isDisc record's
// own (interpolated) time, else the last close folded into the session, else
// this collector's clock translated into the server's -- a session that reached
// its disconnect always has an end.
//
   s.end = tRec;
   if (s.end <= 0 && u) s.end = (double)u->sLast;
   if (s.end <= 0)
      {// The offset feeding this translation is estimated from what the server
       // reports, so a producer sending nonsense window times can drive it
       // arbitrarily wrong in either direction. Off the epoch downward it is
       // caught below; far into the future it becomes the document's record
       // timestamp and a strict consumer refuses it outright (Loki's OTLP
       // ingester allows minutes of grace, and a refused body is lost), so an
       // estimate beyond ordinary skew falls back to this collector's own
       // clock. The server-stamped rungs above are deliberately not clamped:
       // they are measurements, reported in the server's clock like every
       // other document's times.
       s.end = toServerClock(srv, (double)Now());
       if (s.end > (double)Now() + kMaxFutureSkew) s.end = (double)Now();
      }
// isoTime renders a non-positive time as an empty string, which is what a
// strict consumer chokes on -- the very failure being fixed here -- so fall
// back to this collector's own clock, which is always sane.
//
   if (s.end <= 0) s.end = (double)Now();

// Every record naming this session produced a document, and with --spans a span
// parented by this one, so the window has to reach the last of them however the
// disconnect was timed. It routinely is not: a record's time is interpolated
// across its packet's window, and a close in one f-stream packet and the
// disconnect in the next carry independent estimation error, so an operation that
// really did finish first can come out stamped later. Widened before the begin
// candidates are admitted, since the end is their upper bound -- a late close
// that pushes the end out also admits a login the old bound would have thrown
// away.
//
   if (u && u->sLast > s.end) s.end = u->sLast;

// A candidate is admissible only within [incarnation start, end as widened
// above]. The header's stod is the server's own process start time, so no
// session it reports can predate it: that makes the floor exact in the server's
// clock rather than a guess, and it rejects both a mistranslated collector
// stamp and a rollup restored from an older run. It is not a bound the activity
// widening has to escape -- an interpolated time cannot precede the
// incarnation's first window start, which cannot precede stod. Because
// admission is the only way into the result, stod <= beg <= end holds by
// construction and the duration cannot come out negative.
//
   const double floor = stod > 0 ? (double)stod : 0;
   auto ok = [&](double t) {return t > 0 && t >= floor && t <= s.end;};

// Candidates in decreasing authority. The XROOTD_MON_DISC entry of the t-stream carries the
// server's own connect duration, so it needs no estimation at all; the login
// record's arrival is a true login, but sampled from this collector's clock;
// the first observed activity is exact but late, missing the login and the
// authentication that precede it.
//
   const struct {double t; const char* src;} cand[] =
      {{u ? (double)u->sLogin : 0,                                 "login"},
       {(u && u->connT > 0) ? toServerClock(srv, (double)u->connT) : 0,
                                                                   "connect"},
       {u ? u->sFirst : 0,                                 "first_activity"}};

// The earliest admissible candidate wins, ties going to the more authoritative
// one. Taking the earliest rather than the most authoritative is what keeps the
// window around its own activity: a login is exact only to the second the
// server reported it in, while an open is interpolated in a different stream's
// window, so an open that predates the login estimate is not a session that
// started late -- it is a start that came out too late, and preferring it would
// leave the file span hanging off the front of its parent.
//
   for (const auto& c : cand)
       if (ok(c.t) && (s.beg <= 0 || c.t < s.beg)) {s.beg = c.t; s.src = c.src;}

// Nothing survived admission (no login record, no activity, or all of it
// outside the incarnation): the session is reported as an instant.
//
   if (s.beg <= 0) {s.beg = s.end; s.src = "disconnect";}

   return s;
}

/******************************************************************************/
/*                             E m i t D i s c                                */
/******************************************************************************/

void XrdMonDecode::EmitDisc(const std::string& src, int32_t stod, Server& srv,
                            uint32_t userID, double tRec)
{
// The session is over whether or not a document is emitted for it, so the mark
// happens before the emission gate. It used to sit after it, which meant that
// with session emission off -- the default -- `disc` was never set for anyone:
// sessions_open then climbed monotonically (nothing decrements it but this),
// and every spent session looked live to eviction and, now, to the user TTL.
//
// The entry itself stays: a straggling close still resolves its identity
// against it. Guard the decrement, because a duplicated disconnect datagram
// must not count twice.
//
   auto uit = srv.users.find(userID);
   if (uit != srv.users.end() && !uit->second.disc)
      {uit->second.disc  = true;
       uit->second.discT = srv.lastSeen;  // starts the post-disconnect grace
       if (srv.sessions) srv.sessions--;
      }

   if (!emitSessions) return;             // session documents disabled

// Resolve the bounds once: the log attributes, the duration, the envelope
// timestamp and the root span all have to agree, and the resolver is the only
// thing that reconciles the collector's and the server's clocks. The user entry
// is optional -- the login record can have been lost, evicted or never enabled
// -- and the session is still reported when it is missing.
//
   const UserInfo*   u  = uit != srv.users.end() ? &uit->second : nullptr;
   const SessionSpan sp = sessionSpanOf(stod, srv, u, tRec);

   json j;
   otelResource(j, src, stod, srv);
   otelBegin(j, "xrootd.session", sp.end, false);
   json& a = j["attributes"];
   otelIdentity(a, srv, userID);

// The session's aggregated file activity (counters plus a capped recent-file
// list) accumulated from every close that named this user (see foldSession),
// with the resolved bounds and the provenance of the start.
//
   otelSession(a, u, sp.beg, sp.end);
   a["xrootd.session.start_time_source"] = sp.src;

// The session document is the root span of the client's trace (login ->
// disconnect); each per-file operation carries the same traceId.
//
   std::string sess = sessKey(src, stod, userID);
   j["traceId"] = traceIdOf(sess);
   j["spanId"]  = spanIdOf(sess + "|session");
   a["session.id"] = j["traceId"];   // semconv: queryable session correlator

   if (metrics)
      {const std::vector<XrdMetrics::ConstLabel> id =
          {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}};
       metrics->counterSeries("sessions_total", "client sessions ended", id)
               += 1;
       // A separate series rather than a label on sessions_total, which
       // existing dashboards already aggregate. Watching this is how an
       // operator sees a site degrade to guessed session starts.
       auto sl = id; sl.push_back({"source", sp.src});
       metrics->counterSeries("session_starts_total",
                        "client sessions by how the session start was resolved",
                        sl) += 1;
       // How long clients stay connected, per cluster. sessionSpanOf always
       // returns beg <= end, and the guessed-start cases (see the source label
       // above) are in here too -- a "disconnect" start makes this zero, which
       // is why the two series are worth reading together. Labeled by cluster
       // alone: a bucket set per server would be an order of magnitude more
       // series for a distribution that is read per cluster anyway.
       metrics->histogramSeries("session_duration_seconds",
                        "client session wall-clock duration",
                        {1,10,60,300,1800,3600,7200,21600,86400},
                        {{"cluster", srv.mtrCluster}})
               .observe(std::max(0.0, sp.end - sp.beg));
      }

// The session span is the trace root (no parent), covering the whole session as
// resolved above. A filtered-out session takes its span with it.
//
   if (emitDoc(j, srv)) emitSpan(j, "session", sp.beg, sp.end, std::string());
}

/******************************************************************************/
/*                        D r o p U s e r F i l e s                           */
/******************************************************************************/

void XrdMonDecode::DropUserFiles(const std::string& src, Server& srv,
                                 uint32_t userID)
{
   auto uf = srv.userFiles.find(userID);
   if (uf == srv.userFiles.end()) return;

   uint64_t n = 0;
   for (uint32_t fid : uf->second)
       {auto fit = srv.files.find(fid);
        if (fit == srv.files.end()) continue;
        LruDrop(fit->second.lru);
        srv.files.erase(fit);
        n++;
       }
   srv.userFiles.erase(uf);
   if (!n) return;

   stats.staleOpens += n;
   if (metrics)
      metrics->counterSeries("stale_opens_total",
                    "open-file entries dropped without a close "
                    "(close record lost)", {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}}) += n;
}

/******************************************************************************/
/*                            E m i t C l o s e                               */
/******************************************************************************/

void XrdMonDecode::EmitClose(const std::string& src, int32_t stod, Server& srv,
                             uint32_t fileID, unsigned char recFlag,
                             const unsigned char* rec, int recSize, double tRec)
{
// Always-present I/O byte totals (XrdXrootdMonStatXFR after the 8-byte hdr).
//
   if (recSize < 8 + 24)
      {Malformed(src, XROOTD_MON_MAPFSTA, "bad_record", &srv); return;}
   int64_t rdBytes = ri64(rec + 8);
   int64_t rvBytes = ri64(rec + 16);
   int64_t wrBytes = ri64(rec + 24);

   double durSecs = -1;
   int32_t rdOps = 0, rvOps = 0, wrOps = 0;   // set from the optional ops block
   bool     haveOpen = false;  // matched the open record
   uint32_t openUser = 0;      // user dictid from the open (for session rollup)
   std::string openLfn;        // lfn from the open (for the session rollup)
   double   openTBeg = 0;      // open time (for the file-operation span start)
   double   openTIo  = 0;      // latest I/O record already emitted as this
                               // file's child (for the span end)

// Terminal status is needed up front: it drives the log severity. "forced"
// (disconnect-driven) is not a failure on its own; only a trailing
// XrdXrootdMonStatERR (hasERR) is.
//
   const bool forced = (recFlag & XrdXrootdMonFileHdr::forced) != 0;
   const bool hasErr = (recFlag & XrdXrootdMonFileHdr::hasERR) != 0;

// Read/write categorisation (WLCG operation_type): any write bytes make it a
// write, otherwise it is a read. It names the event, the operation and the span,
// so decide it once.
//
   const char* const opName = (wrBytes > 0) ? "write" : "read";

// One OTel log record: process-level j["resource"] (server) plus event-level
// j["attributes"] with dotted semantic-convention keys. Empty/zero fields are
// omitted. See README.md for the field-to-semconv/WLCG mapping.
//
   json j;
   otelResource(j, src, stod, srv);
   otelBegin(j, (wrBytes > 0) ? "xrootd.write" : "xrootd.read", tRec, hasErr);
   json& a = j["attributes"];

   a["xrootd.operation.name"] = opName;
   a["xrootd.forced_close"]   = forced;
   a["xrootd.read_bytes"]     = rdBytes;
   a["xrootd.readv_bytes"]    = rvBytes;
   a["xrootd.write_bytes"]    = wrBytes;

// Join the matching open record (held since the open packet) to recover the
// path, the user, and the open time. Resolve the user dictid if we have it.
//
   auto fit = srv.files.find(fileID);
   if (fit != srv.files.end())
      {const OpenFile& of = fit->second;
       a["xrootd.open_seen"] = true;
       haveOpen = true;
       openUser = of.user;
       openLfn  = of.lfn;
       openTBeg = of.tOpen;
       openTIo  = of.tIoLast;
       setFile(a, of.lfn);
       a["file.size"] = of.fsz;
       a["xrootd.file.read_write"] = of.rw;
       if (of.tOpen > 0) a["xrootd.operation.start_time"] = isoTime(of.tOpen);
       // Both ends are interpolated within their reporting windows, so the
       // difference is an estimate with fractional seconds; clamp reordering
       // artifacts to zero and round to milliseconds.
       if (of.tOpen > 0 && tRec > 0)
          {durSecs = std::max(0.0, tRec - of.tOpen);
           durSecs = std::round(durSecs * 1000.0) / 1000.0;
           a["xrootd.operation.duration"] = durSecs;}

       // Fills the identity attributes; its VO return value has no metric
       // consumer any more (see the commit that dropped vo_transfers_total).
       otelIdentity(a, srv, of.user);

       // LAN/WAN heuristic: tag the operation local when the client and the
       // reporting server share a registered domain. Only decidable when both
       // are resolvable host names (not IP literals); otherwise left unset.
       // client.address is name-first, so it is the client name when one is
       // known (hostDomain() returns empty for IP literals).
       if (!srv.ident.host.empty())
          {std::string ch = a.value("client.address", std::string());
           std::string cd = hostDomain(ch);
           std::string sd = hostDomain(srv.ident.host);
           if (!cd.empty() && !sd.empty())
              a["xrootd.is_local"] = (cd == sd);
          }
       UnlinkFile(srv, openUser, fileID);   // the close arrived: not stale
       LruDrop(fit->second.lru);   // unlink before erasing the map entry
       srv.files.erase(fit);
      }
      else {a["xrootd.open_seen"] = false;
            stats.orphanCls++;
            if (metrics)
               metrics->counterSeries("orphan_closes_total",
                             "closes without a matching open record "
                             "(open lost or evicted)", {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}}) += 1;
           }

// Trace context: the client session is the trace (keyed by the open's user
// dictid); this file open->close is a span within it.
//
   j["traceId"] = traceIdOf(sessKey(src, stod, openUser));
   j["spanId"]  = fileSpanId(src, stod, fileID);
   a["session.id"] = j["traceId"];   // semconv: queryable session correlator

// Fold this close into its session rollup (emitted in the 'session' document at
// disconnect). Only possible when the open was joined, which carries the user.
//
   if (haveOpen)
      {foldSession(srv, openUser, openLfn, rdBytes, rvBytes, wrBytes, hasErr);
       // The extent of the span emitted just below, so the session is bound to
       // enclose it. The open normally supplies the earlier bound, but a close
       // whose open was never seen (packet lost, or the session predates this
       // decoder) still dates the session at its close.
       NoteActive(srv, openUser, openTBeg > 0 ? openTBeg : tRec, tRec);
      }

// Optional op-count detail (XrdXrootdMonStatOPS) when "ops" was configured.
//
   if ((recFlag & XrdXrootdMonFileHdr::hasOPS) && recSize >= 8 + 24 + 48)
      {const unsigned char* o = rec + 8 + 24;
       rdOps = ri32(o + 0);
       rvOps = ri32(o + 4);
       wrOps = ri32(o + 8);
       a["xrootd.read_ops"]   = rdOps;
       a["xrootd.readv_ops"]  = rvOps;
       a["xrootd.write_ops"]  = wrOps;
       a["xrootd.readv_segs"] = ri64(o + 16);

       // Request-size extremes, which say two different things by their
       // presence. The server zeroes a pair whose operation never ran
       // (XrdXrootdMonFile.cc), so 0/0 means "did not happen". But the extremes
       // are only maintained for a file tracked at XrdXrootdFileStats::monOps
       // or above; at monOn the counts are real while the extremes still hold
       // the unset sentinel, which reaches the wire. Omit those rather than
       // report 2^31-1 as a minimum: absent means "not measured".
       //
       auto minmax = [&](const char* kmn, const char* kmx, int32_t mn, int32_t mx)
                       {if (mn != 0x7fffffff) {a[kmn] = mn; a[kmx] = mx;}};
       minmax("xrootd.read_min",  "xrootd.read_max",
              ri32(o + 24), ri32(o + 28));
       minmax("xrootd.readv_min", "xrootd.readv_max",
              ri32(o + 32), ri32(o + 36));
       minmax("xrootd.write_min", "xrootd.write_max",
              ri32(o + 40), ri32(o + 44));

       // Segments per readv (the OSG collector's read_vector_count_min/max):
       // 16-bit, so a sentinel of its own, and it tells a few large vectored
       // reads apart from many small ones at the same byte total. Same
       // presence rule as the size extremes above.
       //
       if (int16_t rsMin = ri16(o + 12); rsMin != 0x7fff)
          {a["xrootd.readv_segs_min"] = rsMin;
           a["xrootd.readv_segs_max"] = ri16(o + 14);
          }

       // Optional sum-of-squares (XrdXrootdMonStatSSQ) when "ssq" configured.
       //
       if ((recFlag & XrdXrootdMonFileHdr::hasSSQ) && recSize >= 8 + 24 + 48 + 32)
          {const unsigned char* s = o + 48;
           a["xrootd.read_sumsq"]  = rdbl(s + 0);
           a["xrootd.readv_sumsq"] = rdbl(s + 8);
           a["xrootd.rsegs_sumsq"] = rdbl(s + 16);
           a["xrootd.write_sumsq"] = rdbl(s + 24);
          }
      }

// Terminal status (xrootd.operation.state). A close carrying a trailing
// XrdXrootdMonStatERR (hasERR) reports an aborted/failed operation; the error
// block trails any XrdXrootdMonStatOPS/SSQ blocks. Otherwise the close is the
// authoritative success report.
//
   int errOff = 8 + 24;
   if (recFlag & XrdXrootdMonFileHdr::hasOPS)
      {errOff += 48;
       if (recFlag & XrdXrootdMonFileHdr::hasSSQ) errOff += 32;
      }
   if ((recFlag & XrdXrootdMonFileHdr::hasERR) && recSize >= errOff + 8)
      {std::string cat = otelError(a, rec + errOff, recSize - errOff);
       stats.failed++;
       if (metrics)
          metrics->counterSeries("errors_total",
                       "file operations that concluded unsuccessfully",
                       {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer},
                        {"error_type", cat.empty() ? "unknown" : cat}})
                  += 1;
      }
   else a["xrootd.operation.state"] = "Successful";

// Aggregate into bounded-cardinality Prometheus series. Per-file detail stays
// in the document sink; here we keep the counts and volumes a time-series
// store can hold, split the same three ways the document reports them.
//
   if (metrics)
      {const std::vector<XrdMetrics::ConstLabel> id =
          {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}};
       auto perOp = [&](const char* name, const char* help, const char* op,
                        int64_t n)
                      {if (n <= 0) return;      // negative means a corrupt
                       auto l = id;             // record, and these are unsigned
                       l.push_back({"op", op});
                       metrics->counterSeries(name, help, l) += (uint64_t)n;
                      };
       // Counts and volumes are not equally available. The bytes come from the
       // fstat XFR block and are always there; the request counts come from
       // the optional OPS block and only move when the server config includes
       // "ops". open and close always tick.
       perOp("io_total", kIoTotalHelp, "close", 1);
       perOp("io_total", kIoTotalHelp, "read",  rdOps);
       perOp("io_total", kIoTotalHelp, "readv", rvOps);
       perOp("io_total", kIoTotalHelp, "write", wrOps);
       perOp("io_bytes_total", kIoBytesHelp, "read",  rdBytes);
       perOp("io_bytes_total", kIoBytesHelp, "readv", rvBytes);
       perOp("io_bytes_total", kIoBytesHelp, "write", wrBytes);

       // The same volumes again, attributed to the client application rather
       // than to the server: which workload is reading a cluster, not which
       // node served it. Read the name back off the attributes otelIdentity
       // already resolved, so the precedence lives in exactly one place.
       // No server label here -- app x server is the one product with real
       // cardinality risk, and the question this answers is a per-cluster one.
       const std::string app = appLabel(a);
       auto perApp = [&](const char* op, int64_t n)
                       {if (n <= 0) return;
                        metrics->counterSeries("app_io_bytes_total",
                                 kAppBytesHelp,
                                 {{"cluster", srv.mtrCluster}, {"app", app},
                                  {"op", op}}) += (uint64_t)n;
                       };
       perApp("read",  rdBytes);
       perApp("readv", rvBytes);
       perApp("write", wrBytes);
      }

   stats.docs++;

// Companion span for this file operation (open -> close), child of the session
// span. Start at the open time when known, else the close time. The end also
// covers any I/O record already emitted as this file's child: those go out as
// they arrive, long before this close, so clamping them to it was never an
// option and the span has to reach them instead. It normally does not have to
// move -- the clamp in DecodeTStream has already bounded them by the collector's
// own clock -- and this is deliberately not folded into
// xrootd.operation.duration, which stays the open -> close estimate rather than
// absorbing another stream's windowing error.
//
   if (emitDoc(j, srv))
      emitSpan(j, opName,
               openTBeg > 0 ? openTBeg : tRec, std::max(tRec, openTIo),
               spanIdOf(sessKey(src, stod, openUser) + "|session"));
}

/******************************************************************************/
/*                             o t e l E r r o r                              */
/******************************************************************************/

std::string XrdMonDecode::otelError(json& a, const unsigned char* err,
                                    int errLen)
{
// XrdXrootdMonStatERR: ecode(4) + ecat(1) + rsvd(3). The category names the
// operation that failed. It becomes xrootd.operation.name unless the record
// already has one: a failed close keeps its read or write direction, and the
// category still goes to errors_total{category} through the return value.
// error.type is the name of the kXR code, which has a low cardinality.
//
   if (errLen < (int)sizeof(XrdXrootdMonStatERR)) return "";
   std::string cat = errCatName((unsigned char)err[4]);
   const int32_t code = ri32(err);
   a["xrootd.operation.state"] = "Failed";
   if (!a.contains("xrootd.operation.name")) a["xrootd.operation.name"] = cat;
   a["xrootd.error.code"] = code;
   const char* name = XProtocol::errName(code);
   a["error.type"] = (*name == '!' ? "unknown error" : name);
   return cat;
}

/******************************************************************************/
/*                            E m i t E r r o r                               */
/******************************************************************************/

void XrdMonDecode::EmitError(const std::string& src, int32_t stod, Server& srv,
                             unsigned char recFlag, const unsigned char* rec,
                             int recSize, double tRec)
{
// Report an open that failed, so that no isOpen or isClose record exists.
// Layout: Hdr(8) + XrdXrootdMonStatERR(8) + user dictid(4) + lfn (hasLFN).
// The record has no dictid for the path: Hdr.fileID is zero, the server sends
// no "d" mapping record, and the lfn is always present.
//
   const int errOff = 8, userOff = errOff + 8, lfnOff = userOff + 4;
   if (recSize < lfnOff)
      {Malformed(src, XROOTD_MON_MAPFSTA, "bad_record", &srv); return;}

   json j;
   otelResource(j, src, stod, srv);
   json& a = j["attributes"];

   if ((recFlag & XrdXrootdMonFileHdr::hasLFN) && recSize > lfnOff)
      {const char* l = (const char*)(rec + lfnOff);
       std::string lfn(l, strnlen(l, recSize - lfnOff));
       Scrub(lfn);
       setFile(a, lfn);
      }

   const uint32_t user = rd32(rec + userOff);
   if (user)
      {otelIdentity(a, srv, user);
       // A failed operation still dates the session: it happened while the
       // client was connected, and a session may consist of nothing else.
       NoteActive(srv, user, tRec);
      }

   std::string cat = otelError(a, rec + errOff, recSize - errOff);

// The event names the operation that failed, which only the error block's
// category byte knows -- hence the envelope is written here rather than up
// front. Severity is ERROR: this record is terminal. Filling
// j["attributes"]["event.name"] after `a` was taken is safe; a json object is
// a std::map, so inserting keys never invalidates a reference to an existing
// one.
//
   const std::string evName = "xrootd." + (cat.empty() ? std::string("unknown")
                                                       : cat);
   otelBegin(j, evName.c_str(), tRec, true);

// Trace context: session trace keyed by the user dictid; the failed operation
// is its own span.
//
   std::string sess = sessKey(src, stod, user);
   j["traceId"] = traceIdOf(sess);
   j["spanId"]  = spanIdOf(sess + "|err|" + std::to_string((int64_t)tRec));
   a["session.id"] = j["traceId"];   // semconv: queryable session correlator

   if (metrics)
      metrics->counterSeries("errors_total",
                   "file operations that concluded unsuccessfully",
                   {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer},
                    {"error_type", cat.empty() ? "unknown" : cat}}) += 1;

   stats.failed++;
   stats.docs++;

// Companion span for the failed operation (zero-duration, ERROR status), child
// of the session span.
//
   if (emitDoc(j, srv))
      emitSpan(j, cat.empty() ? "operation" : cat.c_str(), tRec, tRec,
               spanIdOf(sess + "|session"));
}

/******************************************************************************/
/*                        D e c o d e T S t r e a m                           */
/******************************************************************************/

void XrdMonDecode::DecodeTStream(const std::string& src, int32_t stod,
                                 Server& srv, const unsigned char* p, int len)
{
// The "t" stream is an array of fixed 16-byte XrdXrootdMonTrace records. The
// first byte discriminates the record; values with the high bit clear are I/O
// (read/write) entries, the rest are markers (open/close/disc/window/...).
// A payload that is not a whole number of records was truncated somewhere;
// the leftover bytes are dropped, but the packet is flagged.
//
   if (len % 16) Malformed(src, XROOTD_MON_MAPTRCE, "trailing_bytes", &srv);

// Pre-pass: estimate each record's time. window timing marks bound the records
// between them (arg2 is the start of the window that follows, arg1 the end of
// the one that precedes), and records are appended in time order, so each
// segment's records are spread linearly across its window instead of all
// collapsing onto the window boundary.
//
   const int nRec = len / 16;
   std::vector<double> tOf((size_t)nRec, 0.0);
   {int     segFirst = 0;   // first record index of the open segment
    int32_t segBeg   = 0;   // its window start (0 before the first mark)
    auto fill = [&](int i0, int i1, double t0, double t1)
        {if (t0 <= 0) t0 = t1;
         if (t1 <  t0) t1 = t0;
         int n = i1 - i0;
         for (int k = 0; k < n; k++)
             tOf[i0 + k] = n > 1 ? t0 + (t1 - t0) * k / (n - 1) : t0;
        };
    for (int i = 0; i < nRec; i++)
        {const unsigned char* r = p + i * 16;
         if (r[0] != XROOTD_MON_WINDOW) continue;
         fill(segFirst, i, segBeg, ri32(r + 8));   // arg1: previous window end
         segBeg   = ri32(r + 12);                  // arg2: next window start
         segFirst = i + 1;
        }
    fill(segFirst, nRec, segBeg, segBeg);          // records after the last mark
   }

   for (int off = 0; off + 16 <= len; off += 16)
       {const unsigned char* a0 = p + off;       // arg0 (8)
        const unsigned char* a1 = p + off + 8;   // arg1 (4)
        const unsigned char* a2 = p + off + 12;  // arg2 (4)
        unsigned char disc = a0[0];
        double tRec = tOf[off / 16];

        stats.traces++;

// A window timing mark has the server id in the low 48 bits of arg0.
//
        if (disc == XROOTD_MON_WINDOW)
           {NoteServerId(src, srv, ri64(a0)); continue;}

// A disconnect here carries the connect duration the server measured itself,
// which dates the session's login exactly and in the server's own clock. Take
// it before the emission gate: it costs a subtraction and a lookup, and the
// session document it improves is produced from the f stream, which a site can
// well be running without the (much higher volume) trace emission.
//
        if (disc == XROOTD_MON_DISC)
           NoteLogin(srv, rd32(a2), tRec, ri32(a1));

        if (!traces) continue;   // only counting unless trace emission is on

        json j;
        otelResource(j, src, stod, srv);
        json& a = j["attributes"];
        const char* ev = nullptr;   // event.name, set once the record type known
        uint32_t fileID  = 0;       // file dictid of a file-scoped record
        uint32_t discUser = 0;      // user dictid of an XROOTD_MON_DISC entry

        auto lfnOf = [&](uint32_t id)
            {auto it = srv.paths.find(id);
             if (it != srv.paths.end())
                {Touch(it->second.lru); setFile(a, it->second.val);}
             a["xrootd.file.id"] = id;
             fileID = id;
            };

        if ((disc & 0x80) == 0)            // read/write I/O entry
           {int64_t  offset = ri64(a0);
            int32_t  length = ri32(a1);
            ev = length < 0 ? "xrootd.io.write" : "xrootd.io.read";
            a["xrootd.io.offset"] = offset;
            a["xrootd.io.length"] = length < 0 ? -(int64_t)length
                                               :  (int64_t)length;
            lfnOf(rd32(a2));
           }
        else switch(disc)
           {case XROOTD_MON_OPEN:
                 {unsigned char b[8]; std::memcpy(b, a0, 8); b[0] = 0;
                  ev = "xrootd.io.open"; a["file.size"] = (int64_t)rd64(b);
                  lfnOf(rd32(a2));
                 }
                 break;
            case XROOTD_MON_CLOSE:
                 {uint64_t rB = (uint64_t)rd32(a0 + 4) << a0[1];
                  uint64_t wB = (uint64_t)rd32(a1)     << a0[2];
                  ev = "xrootd.io.close";
                  a["xrootd.read_bytes"]  = rB;
                  a["xrootd.write_bytes"] = wB; lfnOf(rd32(a2));
                 }
                 break;
            case XROOTD_MON_DISC:
                 {ev = "xrootd.io.disconnect";
                  discUser = rd32(a2);
                  // The connect duration bounds the session at both ends, so
                  // report them the same way the session document does -- same
                  // keys, same types, so the two producers do not disagree.
                  const int32_t csec = ri32(a1);
                  const double  beg  = tRec - (double)csec;
                  if (csec >= 0 && tRec > 0)
                     {if (beg > 0) a["xrootd.session.start_time"] = isoTime(beg);
                      a["xrootd.session.end_time"] = isoTime(tRec);
                     }
                  a["xrootd.session.duration"] = csec < 0 ? 0.0 : (double)csec;
                  otelIdentity(a, srv, discUser);
                 }
                 break;
            case XROOTD_MON_READV:
            case XROOTD_MON_READU:
                 ev = "xrootd.io.readv"; lfnOf(rd32(a2));
                 break;
            case XROOTD_MON_APPID:
                 {char b[13]; std::memcpy(b, a0 + 4, 12); b[12] = 0;
                  ev = "xrootd.io.appid"; a["xrootd.app"] = b;
                 }
                 break;
            default: continue;   // REDHOST and anything else: skip
           }

// Trace context: correlate the record with its client session so tracing
// backends nest the detail under the file/session span. A true I/O op
// (read/write/readv) becomes its own span, a child of the file's span,
// so with --spans the waterfall reads session -> file -> I/O; its log carries
// that span's id. A file marker (open/close) instead maps onto the file span
// itself, and a disconnect onto the session span (keyed like EmitClose /
// EmitDisconnect). The opening user is resolved from the file dictid; when the
// open was not seen (or user monitoring is off) it degrades to the same
// session-less key EmitClose already uses. An appid record carries no dictid,
// so it stays uncorrelated.
//
        const bool ioOp = (disc & 0x80) == 0 || disc == XROOTD_MON_READV
                                             || disc == XROOTD_MON_READU;
        if (fileID)
           {uint32_t openUser = 0;
            auto fit = srv.files.find(fileID);
            // The time above is only as good as this stream's windowing, and
            // that is much coarser than the bounds of the file the record is
            // on: records between two window timing marks are spread across the
            // window, and those after the last mark all land on its start,
            // there being nothing yet to bound them above. Measured against a
            // real server the gap runs to tens of seconds either way, against
            // file spans a fraction of a second long -- so this record's own
            // estimate is the weaker of the two and gets clamped, rather than
            // the file span being stretched out to reach it.
            //
            // The bounds are physical, not heuristic. This one needs nothing
            // correlated: whatever the stream says, the I/O cannot have
            // happened after the packet reporting it arrived here.
            //
            const double tNow = toServerClock(srv, (double)Now());
            if (tNow > 0 && tRec > tNow) tRec = tNow;

            if (fit != srv.files.end())
               {OpenFile& of = fit->second;
                openUser = of.user;
                // And it cannot precede the open of the file it is on. The
                // close would be the tighter upper bound, but it has not
                // arrived -- this record goes out long before it -- so
                // EmitClose widens the file span over whatever is left.
                if (of.tOpen > 0 && tRec < of.tOpen) tRec = of.tOpen;
                if (tRec > of.tIoLast) of.tIoLast = tRec;
               }
            // The clamped record still becomes a document, and a span under the
            // session's, so the session has to cover it however the streams'
            // estimates fall out. Behind the emission gate above on purpose:
            // with traces off there is no document here to enclose.
            NoteActive(srv, openUser, tRec);
            std::string tid = traceIdOf(sessKey(src, stod, openUser));
            j["traceId"] = tid;
            j["spanId"]  = ioOp ? spanIdOf(src + "|" + std::to_string(stod)
                                     + "|io|" + std::to_string(stats.traces))
                                : fileSpanId(src, stod, fileID);
            a["session.id"] = tid;
           }
        else if (disc == XROOTD_MON_DISC)
           {std::string sess = sessKey(src, stod, discUser);
            std::string tid  = traceIdOf(sess);
            j["traceId"] = tid;
            j["spanId"]  = spanIdOf(sess + "|session");
            a["session.id"] = tid;
           }

        otelBegin(j, ev, tRec, false);
        const bool sent = emitDoc(j, srv);

// The close is the last record of the t-stream that refers to the dictid of
// the file, so its "d" path has no more use.
//
        if (disc == XROOTD_MON_CLOSE)
           if (auto it = srv.paths.find(fileID); it != srv.paths.end())
              {LruDrop(it->second.lru); srv.paths.erase(it);}

// With --spans, an I/O op also appears as a child span under the file's
// span (emitSpan is a no-op otherwise); ev is "xrootd.io.<op>", so skipping the
// prefix names the span with the bare operation. I/O entries are instants: the
// span is zero-length at the record's (clamped) time.
//
// A record whose open has not been seen is a span this decoder cannot place:
// the trace id falls back to the session-less key while
// the parent id is still the file's, so it lands in one trace claiming a parent
// in another, and the clamp above had no open time to bound it by. It is still
// emitted -- the two streams flush on their own schedules and the I/O record
// routinely overtakes the open, so withholding those would leave a busy server
// emitting almost no I/O spans at all. See README.md ("Span nesting") for what
// this costs and why fixing it is a change to the correlation model.
//
        constexpr std::size_t kIoEvPfx = sizeof("xrootd.io.") - 1;
        if (sent && ioOp && fileID)
           emitSpan(j, ev + kIoEvPfx, tRec, tRec, fileSpanId(src, stod, fileID));
       }
}

/******************************************************************************/
/*                        D e c o d e G S t r e a m                           */
/******************************************************************************/

namespace
{
const char* gsProvider(unsigned char t)
{
   switch(t)
         {case XROOTD_MON_GSCCM: return "ccm";
          case XROOTD_MON_GSPFC: return "pfc";
          case XROOTD_MON_GSTCP: return "tcpmon";
          case XROOTD_MON_GSTPC: return "tpc";
          case XROOTD_MON_GSTHR: return "throttle";
          case XROOTD_MON_GSOSS: return "oss";
          case XROOTD_MON_GSHTP: return "http";
          default:               return "unknown";
         }
}

// Read an unsigned integer field from a g-stream JSON payload (0 if absent).
//
uint64_t jU(const json& j, const char* key)
{
   auto it = j.find(key);
   if (it == j.end() || !it->is_number()) return 0;
   if (it->is_number_unsigned()) return it->get<uint64_t>();
   long long v = it->get<long long>();
   return v < 0 ? 0 : (uint64_t)v;
}

// Aggregate one parsed g-stream record into bounded-cardinality Prometheus
// series. `prev` retains the last cumulative value for providers (oss) that
// report running totals, so they become counter deltas. `id` is the caller's
// {cluster, server} label pair, which every series extends; `src` stays the
// raw sender because the `prev` baselines are keyed by it and ReapServers
// prunes them by that prefix.
//
void gsAggregate(XrdMetrics::Subsystem* M,
                 std::unordered_map<std::string, uint64_t>& prev,
                 unsigned char provByte, const std::string& src,
                 const std::vector<XrdMetrics::ConstLabel>& id, const json& j)
{
// Extend the identity with one more label, keeping {cluster, server} leading
// so every family in this function shares a schema prefix.
//
   auto with = [&id](std::vector<XrdMetrics::ConstLabel> more)
      {std::vector<XrdMetrics::ConstLabel> l = id;
       l.insert(l.end(), more.begin(), more.end());
       return l;
      };

// Turn a running total into a counter increment (skip the first observation,
// which only establishes the baseline; treat a decrease as a counter reset).
//
   auto delta = [&](const char* name, const char* help, std::vector<XrdMetrics::ConstLabel> lbl,
                    const std::string& key, uint64_t cur)
      {auto it = prev.find(key);
       bool first = (it == prev.end());
       uint64_t pv = first ? 0 : it->second;
       prev[key] = cur;
       if (first) return;
       uint64_t d = cur >= pv ? cur - pv : cur;
       if (d) M->counterSeries(name, help, lbl) += d;
      };

   switch(provByte)
         {case XROOTD_MON_GSOSS:   // cumulative op counters
               {static const std::pair<const char*,const char*> ops[] =
                   {{"read","reads"},{"write","writes"},{"stat","stats"},
                    {"pgread","pgreads"},{"pgwrite","pgwrites"},{"readv","readvs"},
                    {"dirlist","dirlists"},{"truncate","truncates"},
                    {"unlink","unlinks"},{"chmod","chmods"},{"open","opens"},
                    {"rename","renames"}};
                for (auto& op : ops)
                    {auto l = with({{"op", op.first}});
                     std::string base = src + "|oss|" + op.first;
                     delta("oss_ops_total",
                           "OSS plugin operations", l, base, jU(j, op.second));
                     std::string slowKey = std::string("slow_") + op.second;
                     delta("oss_slow_ops_total",
                           "OSS plugin slow operations", l, base + "|slow",
                           jU(j, slowKey.c_str()));
                    }
               }
               break;

          case XROOTD_MON_GSPFC:   // per file_close event
               {auto ev = j.find("event");
                if (ev == j.end() || *ev != "file_close") break;
                M->counterSeries("pfc_file_closes_total",
                           "proxy-cache file closes", id) += 1;
                auto pfcBytes = [&](const char* source, const char* field)
                   {uint64_t v = jU(j, field);
                    if (v) M->counterSeries("pfc_bytes_total",
                                "proxy-cache bytes by source",
                                with({{"source", source}})) += v;
                   };
                pfcBytes("hit",      "b_hit");
                pfcBytes("miss",     "b_miss");
                pfcBytes("bypass",   "b_bypass");
                pfcBytes("disk",     "b_todisk");
                pfcBytes("prefetch", "b_prefetch");
               }
               break;

          case XROOTD_MON_GSTPC:   // per completed third-party copy
               {// The server sends the copies over root:// and over HTTP on
                // this one stream. "TPC" names the protocol.
                std::string proto = "unknown", type = "unknown";
                double tBeg = 0, tEnd = 0;
                int rc = 0;
                if (auto p = j.find("TPC"); p != j.end() && p->is_string())
                   proto = p->get<std::string>();
                auto xq = j.find("Xeq");
                if (xq != j.end() && xq->is_object())
                   {auto t = xq->find("Type");
                    if (t != xq->end() && t->is_string()) type = t->get<std::string>();
                    auto rcit = xq->find("RC");
                    if (rcit != xq->end() && rcit->is_number())
                       rc = rcit->get<int>();
                    if (auto b = xq->find("Beg"); b != xq->end() && b->is_string())
                       tBeg = XrdMonTpcTime(b->get<std::string>());
                    if (auto e = xq->find("End"); e != xq->end() && e->is_string())
                       tEnd = XrdMonTpcTime(e->get<std::string>());
                   }
                uint64_t size = jU(j, "Size");
                M->counterSeries("tpc_total", "third-party copies",
                           with({{"network_protocol_name", proto}, {"type", type},
                                 {"result", rc == 0 ? "ok" : "error"}})) += 1;
                if (size)
                   M->counterSeries("tpc_bytes_total",
                              "third-party copy bytes",
                              with({{"network_protocol_name", proto}, {"type", type}}))
                    += size;

                // The histograms have the cluster and no server: a histogram
                // for each server costs its buckets for each server, and the
                // distribution is read for a cluster.
                const std::vector<XrdMetrics::ConstLabel> dist =
                   {id.front(), {"network_protocol_name", proto}, {"type", type}};

                // The bytes above are counted when the copy ends, so a rate
                // over them shows when copies end, not how fast they are. The
                // seconds of the copies make the average rate computable:
                // bytes / seconds. A record without both times has none.
                if (tBeg > 0 && tEnd >= tBeg)
                   {const double secs = tEnd - tBeg;
                    M->counterSeries<double>("tpc_seconds_total",
                               "seconds that the third-party copies took, "
                               "from the begin to the end of each copy",
                               with({{"network_protocol_name", proto}, {"type", type}}))
                     += secs;
                    M->histogramSeries("tpc_duration_seconds",
                                 "third-party copy duration",
                                 {1,10,60,300,1800,3600,21600,86400}, dist)
                     .observe(secs);
                   }
                M->histogramSeries("tpc_size_bytes",
                             "third-party copy size",
                             {1e6,1e7,1e8,1e9,1e10,1e11,1e12}, dist)
                 .observe((double)size);
               }
               break;

          case XROOTD_MON_GSTHR:   // throttle plugin
               {auto ev = j.find("event");
                if (ev == j.end() || *ev != "throttle_update") break;
                delta("throttle_io_total",
                      "throttle plugin I/O operations", id,
                      src + "|thr|io_total", jU(j, "io_total"));
                auto ia = j.find("io_active");
                if (ia != j.end() && ia->is_number())
                   M->gaugeSeries("throttle_io_active",
                            "throttle plugin in-flight I/O", id)
                    = ia->get<double>();
               }
               break;

          case XROOTD_MON_GSHTP:   // HTTP request activity (cumulative per op/status)
               {// The server leaves a key without requests out of the report.
                // So a key which is new after an earlier report of this
                // server starts at zero: count all its requests. In the first
                // report, a value is the base, as for the other providers.
                const std::string seenKey = src + "|http|";
                const bool seen = prev.count(seenKey) != 0;
                for (auto it = j.begin(); it != j.end(); ++it)
                    {const std::string& key = it.key();
                     if (key.compare(0, 5, "HTTP_") != 0 || !it->is_object())
                        continue;
                     auto us = key.find('_', 5);
                     std::string method = key.substr(5, us == std::string::npos
                                                        ? std::string::npos : us - 5);
                     std::string status = us == std::string::npos ? ""
                                                                  : key.substr(us + 1);
                     auto l = with({{"http_request_method", method},
                                    {"http_response_status_code", status}});
                     const std::string pkey = seenKey + key;
                     if (seen && !prev.count(pkey)) prev[pkey] = 0;
                     delta("http_requests_total",
                           "HTTP requests by method and status", l,
                           pkey, jU(*it, "count"));
                    }
                prev[seenKey] = 1;
               }
               break;

          default: break;         // ccm/tcp: forwarded, not yet aggregated
         }
}
}

void XrdMonDecode::DecodeGStream(const std::string& src, int32_t stod,
                                 Server& srv, const unsigned char* p, int plen)
{
// XrdXrootdMonGS: header(8) + tBeg(4) + tEnd(4) + sID(8); the provider type is
// the top byte of sID. The remainder is newline-separated plugin records
// (JSON or CGI), produced by the oss/pfc/throttle/tpc/http g-streams.
//
   if (plen < 24) {Malformed(src, XROOTD_MON_MAPGSTA, "short_packet", &srv); return;}
   int32_t  tBeg = ri32(p + 8);
   int32_t  tEnd = ri32(p + 12);
   uint64_t sID  = rd64(p + 16);
   unsigned char provByte = (unsigned char)(sID >> 56);
   NoteServerId(src, srv, (int64_t)sID);

   const char* body = (const char*)(p + 24);
   int blen = plen - 24;

   int start = 0;
   for (int i = 0; i <= blen; i++)
       {if (i == blen || body[i] == '\n')
           {int n = i - start;
            if (n > 0) EmitGStreamRecord(src, stod, srv, provByte, tBeg, tEnd,
                                         std::string(body + start, n));
            start = i + 1;
           }
       }
}

/******************************************************************************/
/*                     E m i t G S t r e a m R e c o r d                      */
/******************************************************************************/

void XrdMonDecode::EmitGStreamRecord(const std::string& src, int32_t stod,
                                     Server& srv, unsigned char provByte,
                                     int32_t tBeg, int32_t tEnd,
                                     const std::string& line)
{
   stats.gevents++;
   if (!(gstream || metrics)) return;

   json payload = json::parse(line, nullptr, false);

// (a) aggregate known providers into bounded metrics.
//
   if (metrics && !payload.is_discarded())
      gsAggregate(metrics, gsPrev, provByte, src,
                  {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}},
                  payload);

// (b) forward the record (structured payload) as a document.
//
   if (gstream && (doc || tree))
      {json j;
       otelResource(j, src, stod, srv);
       otelBegin(j, "xrootd.gstream", tEnd ? tEnd : tBeg, false);
       json& a = j["attributes"];
       a["xrootd.gstream.provider"] = gsProvider(provByte);
       if (payload.is_discarded())
            a["xrootd.gstream.data"] = line;
       else a["xrootd.gstream.data"] = payload;
       emitDoc(j, srv);
      }
}

/******************************************************************************/
/*                   D e c o d e G S t r e a m J s o n                        */
/******************************************************************************/

// A g-stream configured with `xrootd.mongstream ... send json` (or `cgi`) ships
// newline-delimited text instead of the binary XrdXrootdMonGS protocol: a header
// object ({"code":"g","pseq":..,"stod":..,"gs":{"type":T,"tbeg":..,"tend":..}})
// followed by the plugins' raw records, one per line. `send json nohdr` omits the
// header, leading straight with a payload object. Decode either shape into the
// same events/metrics as the binary path so a `send json` destination aimed at
// the collector is handled rather than every flush flagged bad_plen.
//
void XrdMonDecode::DecodeGStreamJson(const std::string& src,
                                     const char* buff, int blen)
{
// Isolate the first line and try to read it as a header object.
//
   int hEnd = 0;
   while (hEnd < blen && buff[hEnd] != '\n') hEnd++;
   json hdr = json::parse(buff, buff + hEnd, nullptr, false);

   const bool hasCode = hdr.is_object() && hdr.contains("code")
                     && hdr["code"].is_string();
   const std::string code = hasCode ? hdr["code"].get<std::string>() : "";

// Other JSON monitor packets (the '=' record, the 'd' and 'i' map records)
// also arrive on a `send json` stream. We do not correlate them yet, but they
// must not be mistaken for bad_plen: count them under their stream code and,
// under --debug, surface them.
//
   if (hasCode && code != "g")
      {int32_t stod = (int32_t)hdr.value("stod", 0);
       Server& srv = ServerFor(src, stod);    // refresh lastSeen for reaping
       CountPacket(srv, code.size() == 1 ? streamOf((unsigned char)code[0])
                                         : "unknown", "");
       if (dumpRaw && raw)
          {json j = {{"server", src}, {"code", code},
                     {"note", "json monitor packet (uncorrelated)"}};
           raw(XrdMonDump(j));
          }
       return;
      }

// g-stream. With a header present ('g'), it carries the provider and window and
// is consumed; `nohdr` has none, so the provider stays unknown and the first
// line is already payload.
//
   unsigned char provByte = 0;                // -> gsProvider() "unknown"
   int32_t tBeg = 0, tEnd = 0, stod = 0;
   int     pseq = -1, payloadStart = 0;
   if (hasCode)                               // code == "g"
      {auto gs = hdr.find("gs");
       if (gs != hdr.end() && gs->is_object())
          {std::string t = gs->value("type", "");
           if (!t.empty()) provByte = (unsigned char)t[0];
           tBeg = (int32_t)gs->value("tbeg", 0);
           tEnd = (int32_t)gs->value("tend", 0);
          }
       stod = (int32_t)hdr.value("stod", 0);
       pseq = (int)hdr.value("pseq", -1);
       payloadStart = (hEnd < blen) ? hEnd + 1 : blen;   // consume header line
      }

   Server& srv = ServerFor(src, stod);

// Received/loss accounting, mirroring Process() for the binary path but on the
// JSON pseq, which wraps at 1000 (see XrdXrootdGSReal::hdrJSN) rather than 256.
//
   const char* provider = gsProvider(provByte);
   const std::string seqKey = std::string("g:") + provider;
   CountPacket(srv, "g", provider);
   if (pseq >= 0)
      {auto it = srv.lastPseq.find(seqKey);
       if (it == srv.lastPseq.end()) srv.lastPseq.emplace(seqKey, pseq);
          else
          {int gap = (pseq - ((it->second + 1) % 1000) + 1000) % 1000;
           if (gap > 0 && gap < 500) CountLost(srv, "g", provider, gap);
           it->second = pseq;
          }
      }

// Remaining lines are the plugins' raw records.
//
   int start = payloadStart;
   for (int i = payloadStart; i <= blen; i++)
       if (i == blen || buff[i] == '\n')
          {int n = i - start;
           if (n > 0) EmitGStreamRecord(src, stod, srv, provByte, tBeg, tEnd,
                                        std::string(buff + start, n));
           start = i + 1;
          }
}

/******************************************************************************/
/*                        D e c o d e R S t r e a m                           */
/******************************************************************************/

namespace
{
// Operation that triggered a redirect (low nibble of the record Type byte).
//
const char* redirOp(unsigned char op)
{
   switch(op)
         {case XROOTD_MON_CHMOD:   return "chmod";
          case XROOTD_MON_LOCATE:  return "locate";
          case XROOTD_MON_OPENDIR: return "opendir";
          case XROOTD_MON_OPENC:   return "open";
          case XROOTD_MON_OPENR:   return "open-read";
          case XROOTD_MON_OPENW:   return "open-write";
          case XROOTD_MON_MKDIR:   return "mkdir";
          case XROOTD_MON_MV:      return "mv";
          case XROOTD_MON_PREP:    return "prepare";
          case XROOTD_MON_QUERY:   return "query";
          case XROOTD_MON_RM:      return "rm";
          case XROOTD_MON_RMDIR:   return "rmdir";
          case XROOTD_MON_STAT:    return "stat";
          case XROOTD_MON_TRUNC:   return "truncate";
          default:                 return "unknown";
         }
}
}

void XrdMonDecode::DecodeRStream(const std::string& src, int32_t stod,
                                 Server& srv, const unsigned char* p, int plen)
{
// XrdXrootdMonBurr: header(8) + sID block(8, first byte = REDSID) + an array of
// 8-byte XrdXrootdMonRedir records. A redirect record is followed by a variable
// "<host>:<path>" string occupying its Dent (slot) count of further records.
//
   const int RSZ = 8;
   if (plen < 16) {Malformed(src, XROOTD_MON_MAPREDR, "short_packet", &srv); return;}

   NoteServerId(src, srv, ri64(p + 8));       // the mask removes REDSID

   int32_t tWin = 0;
   int off = 16;                              // past header + sID block
   while(off + RSZ <= plen)
        {const unsigned char* rec = p + off;
         unsigned char type = rec[0];
         stats.records++;

         if (type == XROOTD_MON_REDTIME)       // timing mark: arg1 = time
            {tWin = ri32(rec + 4); off += RSZ; continue;}

         if (!(type & 0x80))                   // not a redirect entry; skip one
            {off += RSZ; continue;}

         unsigned slots = rec[1];              // Dent: following string slots
         int      port  = rd16(rec + 2);
         uint32_t did   = rd32(rec + 4);       // user/session dictid

         // The "<host>:<path>" string spans the next `slots` records. A slot
         // count that runs past the packet means the record was truncated:
         // salvage what is there, but flag the packet.
         const char* sp = (const char*)(p + off + RSZ);
         int savail = plen - (off + RSZ);
         int slen = (int)slots * RSZ;
         if (slen > savail)
            {Malformed(src, XROOTD_MON_MAPREDR, "truncated_string", &srv);
             slen = savail;
            }
         std::string hp(sp, slen > 0 ? strnlen(sp, slen) : 0);
         Scrub(hp);

         stats.redirs++;
         const char* kind = (type & 0xf0) == XROOTD_MON_REDLOCAL
                          ? "local" : "remote";
         if (metrics)
            metrics->counterSeries("redirects_total",
                          "client redirects issued by the server",
                          {{"cluster", srv.mtrCluster}, {"server", srv.mtrServer}, {"kind", kind}}) += 1;
         if (redirects)
            {// A redirect concludes the operation from this (redirector) node's
             // point of view, so it is reported in the same concluded-operation
             // schema as closes and errors, with xrootd.operation.state
             // "Redirected" and the destination under xrootd.redirect.*.
             json j;
             otelResource(j, src, stod, srv);
             otelBegin(j, "xrootd.redirect", tWin, false);
             json& a = j["attributes"];

             a["xrootd.operation.name"]  = redirOp(type & 0x0f);
             a["xrootd.operation.state"] = "Redirected";
             a["xrootd.redirect.kind"]        = kind;
             a["xrootd.redirect.target.port"] = port;
             // hp is "<host>:<path>": the host is the redirect target, the path
             // the lfn the client is being redirected for.
             auto colon = hp.find(':');
             if (colon != std::string::npos)
                {if (colon > 0)
                    a["xrootd.redirect.target.address"] = hp.substr(0, colon);
                 setFile(a, hp.substr(colon + 1));
                }
                else if (!hp.empty()) a["xrootd.redirect.target.address"] = hp;

             otelIdentity(a, srv, did);

             // A redirect concludes an operation the session asked for, and its
             // span hangs off the session's, so it dates the session like any
             // other record naming it -- a client that only ever gets
             // redirected produces no other.
             NoteActive(srv, did, (double)tWin);

             std::string sess = sessKey(src, stod, did);
             j["traceId"] = traceIdOf(sess);
             j["spanId"]  = spanIdOf(sess + "|redir|" + std::to_string(tWin));
             a["session.id"] = j["traceId"];   // semconv session correlator

             stats.docs++;

             // Companion span for the redirect, child of the session span.
             if (emitDoc(j, srv))
                emitSpan(j, "redirect", tWin, tWin,
                         spanIdOf(sess + "|session"));
            }

         off += RSZ * (1 + slots);
        }
}
