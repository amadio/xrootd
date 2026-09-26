/******************************************************************************/
/*                                                                            */
/*                       X r d M o n C o m p a t . c c                        */
/*                                                                            */
/* (c) 2026 by the Board of Trustees of the Leland Stanford, Jr., University  */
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
/*                                                                            */
/******************************************************************************/

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <vector>

#include "XrdApps/XrdMonCollect/XrdMonCompat.hh"

using json = nlohmann::json;

/******************************************************************************/
/*                         L o c a l   H e l p e r s                          */
/******************************************************************************/

namespace
{
// A text attribute, or the default if it is absent or not a text.
//
std::string textOf(const json& obj, const char* key, const char* dflt = "")
{
   auto it = obj.find(key);
   if (it == obj.end() || !it->is_string()) return dflt;
   return it->get<std::string>();
}

// An integer attribute, or the default.
//
long long intOf(const json& obj, const char* key, long long dflt = 0)
{
   auto it = obj.find(key);
   if (it == obj.end() || !it->is_number()) return dflt;
   if (it->is_number_float()) return (long long)it->get<double>();
   return it->get<long long>();
}

// A value of the envelope which is a count of nanoseconds in a text
// ("timeUnixNano"), as Unix seconds with a fraction. 0 if absent.
//
double nanoOf(const json& doc, const char* key)
{
   auto it = doc.find(key);
   if (it == doc.end()) return 0;
   if (it->is_string()) return strtod(it->get<std::string>().c_str(), nullptr) / 1e9;
   if (it->is_number()) return it->get<double>() / 1e9;
   return 0;
}

// The time of an ISO text of the decoder ("YYYY-MM-DDTHH:MM:SS.mmmZ"), as
// Unix seconds with a fraction. 0 if the text is not a time.
//
double isoOf(const std::string& text)
{
   struct tm tmv;
   memset(&tmv, 0, sizeof(tmv));
   const char* rest = strptime(text.c_str(), "%Y-%m-%dT%H:%M:%S", &tmv);
   if (!rest) return 0;
   double frac = 0;
   if (*rest == '.') frac = strtod(rest, nullptr);
   return (double)timegm(&tmv) + frac;
}

// The time as RFC 3339 text in UTC, to the second.
//
std::string rfc3339(double t)
{
   time_t secs = (time_t)t;
   struct tm tmv;
   char buf[40];
   gmtime_r(&secs, &tmv);
   strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmv);
   return buf;
}

// True if the text is an IP address and not a host name: an IPv6 address has
// a colon, and an IPv4 address has only digits and dots.
//
bool isAddress(const std::string& host)
{
   if (host.empty()) return false;
   if (host.find(':') != std::string::npos) return true;
   for (char c : host)
       if (!isdigit((unsigned char)c) && c != '.') return false;
   return true;
}

// The last two labels of a host name ("wn1.example.org" gives "example.org"),
// or nothing for a name with one label. The OSG collector calls this the
// domain.
//
std::string domainOf(const std::string& host)
{
   if (host.empty() || isAddress(host)) return std::string();
   auto last = host.rfind('.');
   if (last == std::string::npos || last == 0) return std::string();
   auto prev = host.rfind('.', last - 1);
   return prev == std::string::npos ? host : host.substr(prev + 1);
}

// The VO text without a second copy of a token ("cms cms" gives "cms"), with
// the first copy kept as it is written. The compare ignores the case.
//
std::string uniqueTokens(const std::string& raw)
{
   std::set<std::string> seen;
   std::string out;
   std::size_t pos = 0;
   while (pos < raw.size())
        {while (pos < raw.size() && isspace((unsigned char)raw[pos])) pos++;
         std::size_t end = pos;
         while (end < raw.size() && !isspace((unsigned char)raw[end])) end++;
         if (end > pos)
            {std::string tok = raw.substr(pos, end - pos), low = tok;
             for (char& c : low) c = (char)tolower((unsigned char)c);
             if (seen.insert(low).second)
                {if (!out.empty()) out.push_back(' ');
                 out += tok;
                }
            }
         pos = end;
        }
   return out;
}

// The components of a path, without empty ones and without ".". A ".."
// removes the component before it.
//
std::vector<std::string> pathParts(const std::string& path)
{
   std::vector<std::string> parts;
   std::size_t pos = 0;
   while (pos <= path.size())
        {std::size_t end = path.find('/', pos);
         if (end == std::string::npos) end = path.size();
         std::string part = path.substr(pos, end - pos);
         if (part == "..") {if (!parts.empty()) parts.pop_back();}
            else if (!part.empty() && part != ".") parts.push_back(part);
         pos = end + 1;
        }
   return parts;
}

bool startsWith(const std::string& s, const char* prefix)
{
   return s.compare(0, strlen(prefix), prefix) == 0;
}

// dirname1, dirname2 and logical_dirname of a file name, by the rules of the
// OSG collector (extractDirnames in collector/correlator.go).
//
void dirnames(const std::string& filename, std::string& d1, std::string& d2,
              std::string& logical)
{
   static const char* const kUnknown = "unknown directory";
   std::vector<std::string> parts = pathParts(filename);
   if (filename.empty() || filename == "unknown" || parts.empty())
      {d1 = d2 = logical = kUnknown; return;}

   auto join = [&](std::size_t n)
      {std::string out;
       for (std::size_t i = 0; i < n && i < parts.size(); i++)
           {out.push_back('/'); out += parts[i];}
       return out;
      };
   std::string clean = join(parts.size());
   d1 = join(1);
   d2 = parts.size() > 1 ? join(2) : d1;

   auto deep = [&](std::size_t n) {return parts.size() >= n ? join(n) : d2;};

   if      (startsWith(clean, "/user"))               logical = d2;
   else if (startsWith(clean, "/osgconnect/public")
        ||  startsWith(clean, "/osgconnect/protected")
        ||  startsWith(clean, "/ospool/PROTECTED"))   logical = deep(3);
   else if (startsWith(clean, "/ospool"))             logical = deep(4);
   else if (startsWith(clean, "/path-facility"))      logical = deep(3);
   else if (startsWith(clean, "/hcc"))                logical = deep(5);
   else if (startsWith(clean, "/pnfs/fnal.gov/usr"))  logical = deep(4);
   else if (startsWith(clean, "/gwdata"))             logical = d2;
   else if (startsWith(clean, "/chtc/"))              logical = "/chtc";
   else if (startsWith(clean, "/icecube/"))           logical = "/icecube";
   else if (startsWith(clean, "/igwn"))               logical = deep(3);
   else if (startsWith(clean, "/store")
        ||  startsWith(clean, "/user/dteam"))         logical = d2;
   else                                               logical = kUnknown;
}

// True if the document is a log record of a file close, and not its span.
//
bool isFileClose(const json& doc)
{
   if (doc.contains("kind") || !doc.contains("attributes")) return false;
   const std::string ev = textOf(doc, "eventName");
   return ev == "xrootd.read" || ev == "xrootd.write";
}

// The parts of a URL "scheme://host[:port]/path".
//
struct Url
{
   std::string scheme, host;
   bool        ok = false;
};

Url urlOf(const std::string& text)
{
   Url u;
   auto sep = text.find("://");
   if (sep == std::string::npos || sep == 0) return u;
   u.scheme = text.substr(0, sep);
   std::size_t beg = sep + 3;
   std::size_t end = text.find_first_of("/?", beg);
   std::string auth = text.substr(beg, end == std::string::npos ? end : end - beg);
   auto at = auth.rfind('@');
   if (at != std::string::npos) auth.erase(0, at + 1);
   if (!auth.empty() && auth[0] == '[')
      {auto close = auth.find(']');
       u.host = auth.substr(1, close == std::string::npos ? close : close - 1);
      }
      else u.host = auth.substr(0, auth.find(':'));
   u.ok = !u.host.empty();
   return u;
}

// Take a field of the OSG record into the WLCG record only when it has a
// value, as the "omitempty" fields of the Go collector do.
//
void copyIfSet(json& to, const char* key, const json& from, const char* fromKey)
{
   auto it = from.find(fromKey);
   if (it == from.end()) return;
   if (it->is_string()  && it->get<std::string>().empty()) return;
   if (it->is_number()  && it->get<double>() == 0)         return;
   if (it->is_boolean() && !it->get<bool>())               return;
   to[key] = *it;
}
}

/******************************************************************************/
/*                        X r d M o n T p c T i m e                           */
/******************************************************************************/

double XrdMonTpcTime(const std::string& text)
{
   struct tm tmv;
   memset(&tmv, 0, sizeof(tmv));
   const char* rest = strptime(text.c_str(), "%Y-%m-%dT%H:%M:%S", &tmv);
   if (!rest) return 0;

   double frac = 0;
   if (*rest == '.')
      {const char* d = rest + 1;
       long usec = 0;
       int n = 0;
       while (n < 6 && d[n] >= '0' && d[n] <= '9') usec = usec * 10 + (d[n++] - '0');
       frac = (double)usec / 1e6;
      }
   return (double)timegm(&tmv) + frac;
}

/******************************************************************************/
/*                               F o r m a t s                                */
/******************************************************************************/

bool XrdMonFormatOf(const std::string& name, XrdMonFormat& format)
{
   if      (name == "otel")    format = XrdMonFormat::Otel;
   else if (name == "osg")     format = XrdMonFormat::Osg;
   else if (name == "wlcg")    format = XrdMonFormat::Wlcg;
   else if (name == "fts-tpc") format = XrdMonFormat::FtsTpc;
   else return false;
   return true;
}

const char* XrdMonFormatName(XrdMonFormat format)
{
   switch (format)
          {case XrdMonFormat::Osg:    return "osg";
           case XrdMonFormat::Wlcg:   return "wlcg";
           case XrdMonFormat::FtsTpc: return "fts-tpc";
           default:                   return "otel";
          }
}

bool XrdMonConvert(XrdMonFormat format, const json& doc,
                   const XrdMonWlcgOptions& opts, json& rec)
{
   switch (format)
          {case XrdMonFormat::Osg:    return XrdMonOsgFileRecord(doc, rec);
           case XrdMonFormat::Wlcg:   return XrdMonWlcgFileRecord(doc, opts, rec);
           case XrdMonFormat::FtsTpc: return XrdMonFtsTpcRecord(doc, rec);
           default:                   return false;
          }
}

/******************************************************************************/
/*                  X r d M o n O s g F i l e R e c o r d                     */
/******************************************************************************/

bool XrdMonOsgFileRecord(const json& doc, json& rec)
{
   if (!isFileClose(doc)) return false;

   static const json kNone = json::object();
   const json& a = doc["attributes"];
   auto rit = doc.find("resource");
   const json& r = (rit != doc.end() && rit->is_object()) ? *rit : kNone;

   json o = json::object();

// Times. The end is the time of the close record. The start is the time of
// the open; a close without its open has the time of the close for both. The
// record has whole seconds.
//
   const long long end = (long long)nanoOf(doc, "timeUnixNano");
   long long start = (long long)isoOf(textOf(a, "xrootd.operation.start_time"));
   if (start <= 0 || start > end) start = end;
   const double seen = nanoOf(doc, "observedTimeUnixNano");
   o["@timestamp"]     = rfc3339(seen > 0 ? seen : (double)end);
   o["start_time"]     = start;
   o["end_time"]       = end;
   o["operation_time"] = end - start;

// The server. The OSG collector knows a server by its address; the name comes
// from a DNS lookup there, and from the server identification record here.
//
   const std::string name = textOf(r, "server.address");
   std::string ip;
   if (auto ips = r.find("host.ip"); ips != r.end() && ips->is_array()
       && !ips->empty() && (*ips)[0].is_string())
      ip = (*ips)[0].get<std::string>();
   if (ip.empty()) ip = name.empty() ? "unknown" : name;
   std::string remote = ip;
   if (long long port = intOf(r, "server.port"); port > 0)
      remote += ":" + std::to_string(port);
   o["serverID"]        = std::to_string(intOf(r, "xrootd.server.incarnation"))
                        + "#" + remote;
   o["server_hostname"] = name.empty() ? ip : name;
   o["server"]          = ip;
   o["server_ip"]       = ip;

// The site of the collector if it has one, else the site name of the server.
//
   std::string site = textOf(r, "xrootd.site");
   if (site.empty()) site = textOf(r, "service.namespace");
   o["site"] = site.empty() ? "UNKNOWN" : site;

// The user. A token replaces user.name and user.id in the document, and the
// values of the login are then in xrootd.login.*.
//
   const bool        token = a.contains("xrootd.login.name");
   const std::string login = token ? textOf(a, "xrootd.login.name")
                                   : textOf(a, "user.name");
   const std::string id    = token ? textOf(a, "xrootd.login.id")
                                   : textOf(a, "user.id");
   o["user"]    = login.empty() ? "unknown" : login;
   o["user_dn"] = id.substr(0, id.find("::"));

   const std::string host = textOf(a, "client.address");
   o["host"] = host.empty() ? "unknown" : host;
   if (std::string dom = domainOf(host); !dom.empty()) o["user_domain"] = dom;

   if (std::string vo = uniqueTokens(textOf(a, "xrootd.auth.organization"));
       !vo.empty())
      o["vo"] = vo;

   if (token)
      {auto put = [&](const char* key, const std::string& v)
                     {if (!v.empty()) o[key] = v;};
       const std::string subject = textOf(a, "user.id");
       const std::string tokUser = textOf(a, "user.name");
       if (subject != id)    put("token_subject",  subject);
       if (tokUser != login) put("token_username", tokUser);
       put("token_org",    textOf(a, "xrootd.vo"));
       put("token_groups", textOf(a, "xrootd.groups"));
       if (auto ro = a.find("user.roles"); ro != a.end() && ro->is_array()
           && !ro->empty() && (*ro)[0].is_string())
          put("token_role", (*ro)[0].get<std::string>());
      }

   if (long long v = intOf(a, "scitags.experiment_id")) o["experiment_id"] = v;
   if (long long v = intOf(a, "scitags.activity_id"))   o["activity_id"]   = v;

// The file
//
   const std::string filename = textOf(a, "file.path", "unknown");
   std::string d1, d2, logical;
   dirnames(filename, d1, d2, logical);
   o["filename"]        = filename;
   o["dirname1"]        = d1;
   o["dirname2"]        = d2;
   o["logical_dirname"] = logical;
   o["filesize"]        = intOf(a, "file.size");

// The protocol of the login: "https" is in url.scheme, because the document
// has "http" as the name of the protocol for both.
//
   std::string prot = textOf(a, "url.scheme");
   if (prot.empty()) prot = textOf(a, "network.protocol.name");
   o["protocol"] = prot.empty() ? "unknown" : prot;

   std::string app = textOf(a, "xrootd.app");
   if (app.empty()) app = textOf(a, "user_agent.original");
   o["appinfo"] = app;
   o["ipv6"]    = textOf(a, "network.type") == "ipv6";

// Bytes and operations. The Go collector takes the "read" fields from the
// single reads only, and its averages are whole numbers. It gives the
// smallest and largest sizes as the server sent them. A size which the server
// did not measure is then the unset value of the server (2^31-1, and 2^15-1
// for the segments of a readv), which the document does not keep: the
// document has the counts and no sizes in this case. Without the counts (no
// "ops" option on the server), all are 0, as in the Go collector.
//
   const long long rd  = intOf(a, "xrootd.read_bytes");
   const long long rv  = intOf(a, "xrootd.readv_bytes");
   const long long wr  = intOf(a, "xrootd.write_bytes");
   const long long rdN = intOf(a, "xrootd.read_ops");
   const long long rvN = intOf(a, "xrootd.readv_ops");
   const long long wrN = intOf(a, "xrootd.write_ops");

   o["read"]  = rd;  o["read_single_bytes"] = rd;
   o["readv"] = rv;
   o["write"] = wr;
   o["read_operations"]        = rdN;
   o["read_single_operations"] = rdN;
   o["read_vector_operations"] = rvN;
   o["write_operations"]       = wrN;

   const bool haveOps = a.contains("xrootd.read_ops");
   auto minOf = [&](const char* key, long long unset)
                   {return intOf(a, key, haveOps ? unset : 0);};
   const long long kUnset32 = 0x7fffffff, kUnset16 = 0x7fff;

   o["read_min"]            = minOf("xrootd.read_min", kUnset32);
   o["read_max"]            = intOf(a, "xrootd.read_max");
   o["read_average"]        = rdN > 0 ? rd / rdN : 0;
   o["read_single_min"]     = o["read_min"];
   o["read_single_max"]     = o["read_max"];
   o["read_single_average"] = o["read_average"];
   o["read_vector_min"]     = minOf("xrootd.readv_min", kUnset32);
   o["read_vector_max"]     = intOf(a, "xrootd.readv_max");
   o["read_vector_average"] = rvN > 0 ? rv / rvN : 0;
   o["write_min"]           = minOf("xrootd.write_min", kUnset32);
   o["write_max"]           = intOf(a, "xrootd.write_max");
   o["write_average"]       = wrN > 0 ? wr / wrN : 0;

   o["read_vector_count_min"]     = minOf("xrootd.readv_segs_min", kUnset16);
   o["read_vector_count_max"]     = intOf(a, "xrootd.readv_segs_max");
   o["read_vector_count_average"] =
      rvN > 0 ? (double)intOf(a, "xrootd.readv_segs") / (double)rvN : 0.0;

   o["read_bytes_at_close"]  = rd;
   o["write_bytes_at_close"] = wr;
   o["HasFileCloseMsg"]      = 1;

   rec = std::move(o);
   return true;
}

/******************************************************************************/
/*                 X r d M o n W l c g F i l e R e c o r d                    */
/******************************************************************************/

bool XrdMonWlcgFileRecord(const json& doc, const XrdMonWlcgOptions& opts,
                          json& rec)
{
   json osg;
   if (!XrdMonOsgFileRecord(doc, osg)) return false;

   json w = json::object();

// A stable id: the trace id names the session and the span id names the file
// in it. The text has the form of a UUID, with the version 8 (an id which the
// application makes) and the usual variant.
//
   std::string hex = textOf(doc, "spanId") + textOf(doc, "traceId");
   for (char& c : hex) if (!isxdigit((unsigned char)c)) c = '0';
   hex.resize(32, '0');
   hex[12] = '8';
   hex[16] = "89ab"[(isdigit((unsigned char)hex[16]) ? hex[16] - '0'
                                                     : (hex[16] | 0x20) - 'a' + 10) & 3];
   const std::string id = hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-"
                        + hex.substr(12, 4) + "-" + hex.substr(16, 4) + "-"
                        + hex.substr(20, 12);

   const std::string dn   = textOf(osg, "user_dn");
   const std::string host = textOf(osg, "server_hostname");

   w["site_name"]     = osg["site"];
   w["fallback"]      = true;
   w["user_dn"]       = dn;
   if (auto cn = dn.rfind("CN="); cn != std::string::npos && cn + 3 < dn.size())
      w["user"]       = dn.substr(cn + 3);
   w["client_host"]   = osg["host"];
   w["client_domain"] = textOf(osg, "user_domain");
   w["server_host"]   = host;
   w["server_domain"] = domainOf(host);
   w["server_ip"]     = osg["server_ip"];
   w["unique_id"]     = id;
   w["file_lfn"]      = osg["filename"];
   w["file_size"]     = osg["filesize"];

   const long long rd = intOf(osg, "read"), rv = intOf(osg, "readv"),
                   wr = intOf(osg, "write");
   w["read_bytes"]        = rd + rv;
   w["read_single_bytes"] = rd;
   w["read_vector_bytes"] = rv;
   w["write_bytes"]       = wr;
   w["ipv6"]              = osg["ipv6"];
   w["start_time"]        = osg["start_time"];
   w["end_time"]          = osg["end_time"];
   w["operation_time"]    = osg["operation_time"];
   w["operation"]         = (rd > 0 || rv > 0) ? "read" : wr > 0 ? "write" : "unknown";
   w["server_site"]       = osg["site"];

   copyIfSet(w, "user_protocol", osg, "protocol");
   copyIfSet(w, "vo",            osg, "vo");
   for (const char* key : {"read_average", "read_bytes_at_close", "read_max",
                           "read_min", "read_operations", "read_single_average",
                           "read_single_max", "read_single_min",
                           "read_single_operations", "read_vector_average",
                           "read_vector_count_average", "read_vector_count_max",
                           "read_vector_count_min", "read_vector_max",
                           "read_vector_min", "read_vector_operations",
                           "write_average", "write_bytes_at_close", "write_max",
                           "write_min", "write_operations", "experiment_id",
                           "activity_id"})
       copyIfSet(w, key, osg, key);

// The names of the SciTags ids, when the collector has the registry
//
   static const json kNone = json::object();
   auto ait = doc.find("attributes");
   const json& a = ait != doc.end() ? *ait : kNone;
   if (std::string v = textOf(a, "scitags.experiment"); !v.empty()) w["experiment"] = v;
   if (std::string v = textOf(a, "scitags.activity");   !v.empty()) w["activity"]   = v;

// CRAB puts the id of the job, the workflow and the retry into the
// application information: "<id>_<url>/<workflow>_<retry>".
//
   const std::string app = textOf(osg, "appinfo");
   auto u1 = app.find('_');
   auto u2 = u1 == std::string::npos ? u1 : app.find('_', u1 + 1);
   if (u2 != std::string::npos && app.find('_', u2 + 1) == std::string::npos)
      {const std::string mid = app.substr(u1 + 1, u2 - u1 - 1);
       auto slash = mid.rfind('/');
       w["CRAB_Id"]       = app.substr(0, u1);
       w["CRAB_Retry"]    = app.substr(u2 + 1);
       w["CRAB_Workflow"] = slash == std::string::npos ? mid : mid.substr(slash + 1);
       for (const char* key : {"CRAB_Id", "CRAB_Retry", "CRAB_Workflow"})
           if (w[key].get<std::string>().empty()) w.erase(key);
      }

   const double seen = nanoOf(doc, "observedTimeUnixNano");
   w["metadata"] = {{"producer",    opts.producer},
                    {"type",        opts.type},
                    {"timestamp",   (long long)((seen > 0 ? seen
                                       : (double)intOf(osg, "end_time")) * 1000.0)},
                    {"type_prefix", "raw"},
                    {"host",        opts.host},
                    {"_id",         id}};

   rec = std::move(w);
   return true;
}

/******************************************************************************/
/*                   X r d M o n F t s T p c R e c o r d                      */
/******************************************************************************/

bool XrdMonFtsTpcRecord(const json& doc, json& rec)
{
   if (doc.contains("kind") || textOf(doc, "eventName") != "xrootd.gstream")
      return false;
   auto ait = doc.find("attributes");
   if (ait == doc.end() || textOf(*ait, "xrootd.gstream.provider") != "tpc")
      return false;
   auto dit = ait->find("xrootd.gstream.data");
   if (dit == ait->end() || !dit->is_object()) return false;
   const json& d = *dit;

   static const json kNone = json::object();
   auto xit = d.find("Xeq");
   const json& x = (xit != d.end() && xit->is_object()) ? *xit : kNone;

   json f = json::object();

   const std::string src = textOf(d, "Src"), dst = textOf(d, "Dst");
   const Url su = urlOf(src), du = urlOf(dst);
   if (!src.empty()) f["src_url"] = src;
   if (!dst.empty()) f["dst_url"] = dst;
   if (su.ok)
      {f["src_hostname"] = su.host;
       f["src_se"]       = su.scheme + "://" + su.host;
       f["src_protocol"] = su.scheme;
      }
   if (du.ok)
      {f["dst_hostname"] = du.host;
       f["dst_se"]       = du.scheme + "://" + du.host;
       f["dst_protocol"] = du.scheme;
      }
   if (su.ok && du.ok) f["t_channel"] = su.host + "__" + du.host;
   if (du.ok)      f["protocol"] = du.scheme;
   else if (su.ok) f["protocol"] = su.scheme;

// The return code. 0 is a copy which is complete; the meaning of another
// value depends on the protocol of the copy (the exit code of the copy
// program for xroot, the HTTP status for HTTP).
//
   const bool      haveRc = x.contains("RC") && x["RC"].is_number();
   const long long rc     = intOf(x, "RC");
   if (haveRc)
      {f["t_error_code"]                = rc;
       f["t_final_transfer_state"]      = rc == 0 ? "Ok" : "Error";
       f["t_final_transfer_state_flag"] = rc == 0 ? 1 : 0;
      }

   if (d.contains("Size") && d["Size"].is_number())
      {const long long size = intOf(d, "Size");
       f["file_size"] = size;
       f["f_size"]    = size;
       if (haveRc && rc == 0) f["tr_bt_transfered"] = size;
      }

// Times in milliseconds since the epoch, and the throughput in bytes for each
// second, as FTS computes it: -1 without a time which is more than zero.
//
   const double beg = XrdMonTpcTime(textOf(x, "Beg"));
   const double end = XrdMonTpcTime(textOf(x, "End"));
   if (beg > 0)
      {const long long ms = std::llround(beg * 1000.0);
       f["timestamp_tr_st"] = ms; f["tr_timestamp_start"] = ms;
      }
   if (end > 0)
      {const long long ms = std::llround(end * 1000.0);
       f["timestamp_tr_comp"] = ms; f["tr_timestamp_complete"] = ms;
      }
   if (beg > 0 && end > 0)
      {const long long ms = std::llround((end - beg) * 1000.0);
       f["transfer_time"]  = ms;
       f["operation_time"] = ms;
       if (f.contains("file_size"))
          f["throughput"] = ms > 0
                          ? (double)f["file_size"].get<long long>() / ((double)ms / 1000.0)
                          : -1.0;
      }

   if (x.contains("Strm") && x["Strm"].is_number()) f["nstreams"] = intOf(x, "Strm");
   if (std::string t = textOf(x, "Type"); !t.empty()) f["transfer_type"] = t;
   if (long long v = intOf(x, "IPv"); v == 4 || v == 6)
      f["ipver"] = v == 6 ? "ipv6" : "ipv4";

// The server which made the report
//
   if (auto rit = doc.find("resource"); rit != doc.end() && rit->is_object())
      {std::string who = textOf(*rit, "service.instance.id");
       if (who.empty()) who = textOf(*rit, "server.address");
       if (!who.empty()) f["endpnt"] = who;
      }

   rec = std::move(f);
   return true;
}
