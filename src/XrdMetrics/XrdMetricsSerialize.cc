/******************************************************************************/
/*                                                                            */
/*               X r d M e t r i c s S e r i a l i z e . c c                  */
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

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include <locale.h>

#include "XrdMetrics/XrdMetricsLabels.hh"
#include "XrdMetrics/XrdMetricsProcess.hh"
#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdMetrics/XrdMetricsSerializer.hh"
#include "XrdMetrics/XrdMetricsValue.hh"

namespace XrdMetrics
{
/******************************************************************************/
/*                       L o c a l   h e l p e r s                           */
/******************************************************************************/

namespace
{
// Escape a label value per the exposition format: backslash, double-quote and
// newline.
//
void appendEscaped(std::string& out, const std::string& val)
{
   for (char c : val)
       switch (c)
             {case '\\': out += "\\\\"; break;
              case '"':  out += "\\\""; break;
              case '\n': out += "\\n";  break;
              default:   out.push_back(c);
             }
}

// Escape HELP text: only backslash and newline are special there.
//
void appendHelpEscaped(std::string& out, const std::string& help)
{
   for (char c : help)
       {     if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else                out.push_back(c);
       }
}

bool nameFirst(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool nameRest(char c)
{
   return nameFirst(c) || (c >= '0' && c <= '9');
}

// Escape a string per RFC 8259 (JSON): the seven short escapes plus \u00XX for
// the remaining control characters.
//
void appendJsonEscaped(std::string& out, const std::string& s)
{
   for (char c : s)
       switch (c)
             {case '"':  out += "\\\""; break;
              case '\\': out += "\\\\"; break;
              case '\n': out += "\\n";  break;
              case '\r': out += "\\r";  break;
              case '\t': out += "\\t";  break;
              case '\b': out += "\\b";  break;
              case '\f': out += "\\f";  break;
              default:
                 if (static_cast<unsigned char>(c) < 0x20)
                    {char u[7];
                     std::snprintf(u, sizeof(u), "\\u%04x", (unsigned)(unsigned char)c);
                     out += u;
                    }
                 else out.push_back(c);
             }
}

// Append a double as a JSON value. Finite values render as a bare JSON number;
// the non-finite values, which JSON cannot express, use the proto3-JSON tokens
// ("NaN"/"Infinity"/"-Infinity") that OTLP consumers accept for double fields.
//
void appendJsonNumber(std::string& out, double v)
{
   if (std::isnan(v)) {out += "\"NaN\"";                          return;}
   if (std::isinf(v)) {out += (v < 0 ? "\"-Infinity\"" : "\"Infinity\""); return;}
   appendValue(out, v);
}

// One OTLP KeyValue with a string value: {"key":"k","value":{"stringValue":"v"}}
//
void appendOtelAttr(std::string& out, const std::string& k, const std::string& v)
{
   out += "{\"key\":\"";
   appendJsonEscaped(out, k);
   out += "\",\"value\":{\"stringValue\":\"";
   appendJsonEscaped(out, v);
   out += "\"}}";
}
}

/******************************************************************************/
/*                           a p p e n d V a l u e                           */
/******************************************************************************/

void appendValue(std::string& out, std::uint64_t v)
{
   char b[20];
   auto r = std::to_chars(b, b + sizeof(b), v);
   out.append(b, r.ptr);
}

void appendValue(std::string& out, std::int64_t v)
{
   char b[21];
   auto r = std::to_chars(b, b + sizeof(b), v);
   out.append(b, r.ptr);
}

void appendValue(std::string& out, double v)
{
   if (std::isnan(v)) {out += "NaN"; return;}
   if (std::isinf(v)) {out += (v < 0 ? "-Inf" : "+Inf"); return;}

#ifdef HAVE_FLOAT_TO_CHARS
   char b[32];
   auto r = std::to_chars(b, b + sizeof(b), v);
   out.append(b, r.ptr);
#else
   appendValuePortable(out, v);
#endif
}

void appendValuePortable(std::string& out, double v)
{
   if (std::isnan(v)) {out += "NaN"; return;}
   if (std::isinf(v)) {out += (v < 0 ? "-Inf" : "+Inf"); return;}

// Write the same text as std::to_chars(double): the shortest digits which
// give the same value back, in the fixed or the scientific form, whichever is
// shorter (the fixed form if they are equal). The text of a bucket bound is
// a label value, so it must be the same on all platforms.
//
// The C locale keeps a locale with a decimal comma out of the output.
//
   static const locale_t cloc = newlocale(LC_NUMERIC_MASK, "C",
                                          static_cast<locale_t>(0));
   const locale_t prev = cloc ? uselocale(cloc) : static_cast<locale_t>(0);

   char e[32];
   for (int prec = 0; prec <= 16; prec++)
      {std::snprintf(e, sizeof(e), "%.*e", prec, v);
       if (std::strtod(e, nullptr) == v) break;
      }

// Split "[-]d[.ddd]e[+-]xx" into the digits and the decimal exponent.
//
   const char* p = e;
   const bool neg = (*p == '-');
   if (neg) p++;
   std::string digits;
   for (; *p && *p != 'e'; p++) if (*p != '.') digits.push_back(*p);
   const int exp10 = (*p == 'e' ? std::atoi(p + 1) : 0);
   const int nd = static_cast<int>(digits.size());

   const int sciLen = nd + (nd > 1 ? 1 : 0) + (std::abs(exp10) >= 100 ? 5 : 4);
   const int fixLen = exp10 >= nd - 1 ? exp10 + 1
                    : exp10 >= 0      ? nd + 1
                                      : nd + 1 - exp10;

   if (fixLen > sciLen) out += e;
      else if (exp10 >= nd - 1)
              {// A whole number: write its exact value, as to_chars does.
               char f[64];
               const int n = std::snprintf(f, sizeof(f), "%.0f", v);
               if (n > 0) out.append(f, static_cast<std::size_t>(n));
              }
      else {if (neg) out.push_back('-');
            if (exp10 >= 0)
               {out.append(digits, 0, exp10 + 1);
                out.push_back('.');
                out.append(digits, exp10 + 1, std::string::npos);
               }
               else {out += "0.";
                     out.append(static_cast<std::size_t>(-exp10 - 1), '0');
                     out += digits;
                    }
           }

   if (cloc) uselocale(prev);
}

/******************************************************************************/
/*                            S e r i e s L a b e l s                        */
/******************************************************************************/

SeriesLabels::SeriesLabels(const LabelContext& ctx, const std::string& metricName,
                           LabelValues vals)
            : ctx_(&ctx), values_(std::move(vals))
{
   buildPrefix(metricName);
}

void SeriesLabels::buildPrefix(const std::string& metricName)
{
   prefix_.reserve(metricName.size() + 64);
   render(prefix_, metricName, true);
   prefix_.push_back(' ');             // the value is appended right after this
}

// Append name{labels} to out, with or without the global labels
//
void SeriesLabels::render(std::string& out, const std::string& metricName,
                          bool withGlobal) const
{
   out += metricName;

   bool any = false;
   auto emit = [&](const std::string& k, const std::string& v)
              {out.push_back(any ? ',' : '{');
               any = true;
               out += k;
               out += "=\"";
               appendEscaped(out, v);
               out.push_back('"');
              };

// A label of the family replaces a global label with the same name
   if (withGlobal && ctx_->global)
      for (auto& kv : *ctx_->global)
          if (!ctx_->hasLabel(kv.first))            emit(kv.first, kv.second);
   for (auto& kv : ctx_->constLabels)               emit(kv.first, kv.second);

   const auto& n = ctx_->schema.names();
   for (std::size_t i = 0; i < n.size(); ++i)
       emit(n[i], i < values_.v.size() ? values_.v[i] : std::string());

   if (any) out.push_back('}');
}

std::string SeriesLabels::snapshotKey() const
{
// The metric name is the start of the cached prefix, up to the labels or to
// the last space. A metric name has no '{' and no space.
//
   const std::string name = prefix_.substr(0, prefix_.find_first_of("{ "));
   std::string key;
   key.reserve(prefix_.size());
   render(key, name, false);
   return key;
}

/******************************************************************************/
/*                              H e l p e r s                                */
/******************************************************************************/

std::string joinName(const std::string& a, const std::string& b)
{
   if (a.empty()) return b;
   if (b.empty()) return a;
   std::string r;
   r.reserve(a.size() + 1 + b.size());
   r.append(a);
   r.push_back('_');
   r.append(b);
   return r;
}

bool validMetricName(const std::string& name)
{
   if (name.empty()) return false;
   if (!(nameFirst(name[0]) || name[0] == ':')) return false;
   for (std::size_t i = 1; i < name.size(); ++i)
       if (!(nameRest(name[i]) || name[i] == ':')) return false;
   return true;
}

bool validLabelName(const std::string& name)
{
   if (name.empty()) return false;
   if (!nameFirst(name[0])) return false;
   for (std::size_t i = 1; i < name.size(); ++i)
       if (!nameRest(name[i])) return false;
   return true;
}

/******************************************************************************/
/*              P r o m e t h e u s T e x t S e r i a l i z e r              */
/******************************************************************************/

void PrometheusTextSerializer::beginFamily(const std::string& name,
                                           MetricKind kind,
                                           const std::string& help)
{
   if (!help.empty())
      {out_ += "# HELP ";
       out_ += name;
       out_.push_back(' ');
       appendHelpEscaped(out_, help);
       out_.push_back('\n');
      }
   out_ += "# TYPE ";
   out_ += name;
   out_.push_back(' ');
   switch (kind)
         {case MetricKind::Counter:   out_ += "counter";   break;
          case MetricKind::Histogram: out_ += "histogram"; break;
          case MetricKind::Summary:   out_ += "summary";   break;
          default:                    out_ += "gauge";     break;
         }
   out_.push_back('\n');
}

template <class T>
void PrometheusTextSerializer::emit(const SeriesLabels& labels, T value)
{
   out_.append(labels.prometheusPrefix());   // cached, pure memcpy
   appendValue(out_, value);
   out_.push_back('\n');
}

void PrometheusTextSerializer::series(const SeriesLabels& l, std::uint64_t v)
{
   emit(l, v);
}

void PrometheusTextSerializer::series(const SeriesLabels& l, std::int64_t v)
{
   emit(l, v);
}

void PrometheusTextSerializer::series(const SeriesLabels& l, double v)
{
   emit(l, v);
}

void PrometheusTextSerializer::histogram(const std::string& fullName,
                                         const SeriesLabels& l,
                                         const HistogramData& d)
{
// The cached prefix is "fullName{labels} " (or "fullName " with no labels);
// strip the name and trailing space to get the "{labels}" portion (or empty),
// then splice in the le label for the per-bucket lines.
//
   const std::string& pfx = l.prometheusPrefix();
   std::string lbls(pfx, fullName.size(), pfx.size() - fullName.size() - 1);

   auto bucket = [&](const std::string& le, std::uint64_t cum)
                {out_ += fullName; out_ += "_bucket";
                 if (lbls.empty()) {out_ += "{le=\""; out_ += le; out_ += "\"}";}
                 else {out_.append(lbls, 0, lbls.size() - 1);
                       out_ += ",le=\""; out_ += le; out_ += "\"}";}
                 out_.push_back(' '); appendValue(out_, cum); out_.push_back('\n');
                };

   std::string le;
   for (std::size_t i = 0; i < d.bounds.size(); ++i)
       {le.clear(); appendValue(le, d.bounds[i]); bucket(le, d.cumulative[i]);}
   bucket("+Inf", d.cumulative.back());

   out_ += fullName; out_ += "_sum"; out_ += lbls;
   out_.push_back(' '); appendValue(out_, d.sum); out_.push_back('\n');
   out_ += fullName; out_ += "_count"; out_ += lbls;
   out_.push_back(' '); appendValue(out_, d.cumulative.back()); out_.push_back('\n');
}

void PrometheusTextSerializer::summary(const std::string& fullName,
                                       const SeriesLabels& l,
                                       const SummaryData& d)
{
// A quantile-less summary is just the _sum and _count lines. The cached prefix
// is "fullName{labels} " (or "fullName " with no labels); reuse the "{labels}"
// portion (or empty) for both lines.
//
   const std::string& pfx = l.prometheusPrefix();
   std::string lbls(pfx, fullName.size(), pfx.size() - fullName.size() - 1);

   out_ += fullName; out_ += "_sum"; out_ += lbls;
   out_.push_back(' '); appendValue(out_, d.sum); out_.push_back('\n');
   out_ += fullName; out_ += "_count"; out_ += lbls;
   out_.push_back(' '); appendValue(out_, d.count); out_.push_back('\n');
}

/******************************************************************************/
/*                   O t e l J s o n S e r i a l i z e r                     */
/******************************************************************************/

// OpenTelemetry semantic-convention schema version this serializer targets.
// Emitted as the schemaUrl on both the ResourceMetrics and ScopeMetrics blocks
// so consumers can resolve the semantics of every attribute key.
//
static constexpr const char* kOtelSchemaUrl =
   "https://opentelemetry.io/schemas/1.45.0";

namespace
{
// The metrics of the standard groups (see Config::standardEnabled) which have
// a name in the semantic conventions: the name of the text output, the name
// of the conventions, and the unit.
//
struct OtelName {const char* text; const char* name; const char* unit;};
const OtelName kOtelNames[] =
   {{"http_server_request_duration_seconds", "http.server.request.duration", "s"},
    {"process_resident_memory_bytes",        "process.memory.usage",         "By"},
    {"process_virtual_memory_bytes",         "process.memory.virtual",       "By"},
    {"process_threads",                      "process.thread.count",         "{thread}"},
    {"process_open_fds",       "process.unix.file_descriptor.count", "{file_descriptor}"}};

// The labels which are attributes of the semantic conventions. A label name
// cannot have a dot, so the text output has an underscore in its place.
//
const std::pair<const char*, const char*> kOtelAttrs[] =
   {{"http_request_method",       "http.request.method"},
    {"http_response_status_code", "http.response.status_code"},
    {"url_scheme",                "url.scheme"},
    {"error_type",                "error.type"},
    {"network_protocol_name",     "network.protocol.name"},
    {"network_protocol_version",  "network.protocol.version"},
    {"network_io_direction",      "network.io.direction"}};

const std::string& otelAttrName(const std::string& label, std::string& buf)
{
   for (const auto& kv : kOtelAttrs)
       if (label == kv.first) {buf = kv.second; return buf;}
   return label;
}

bool endsWith(const std::string& s, const char* suffix)
{
   const std::size_t n = strlen(suffix);
   return s.size() > n && s.compare(s.size() - n, n, suffix) == 0;
}

// The name and the unit of a metric in the form of OpenTelemetry, from the
// name of the text output: the parts with dots between them, no "_total",
// and the unit in its own field. A Prometheus server which receives OTLP
// adds the unit and "_total" again, so it has the names of the text output.
//
void otelName(const std::string& full, const std::string& prefix,
              const std::string& subsystem, MetricKind kind,
              std::string& name, const char*& unit)
{
   unit = nullptr;
   for (const auto& k : kOtelNames)
       if (full == k.text) {name = k.name; unit = k.unit; return;}

   std::size_t pos = 0;
   name.clear();
   for (const std::string* part : {&prefix, &subsystem})
       {if (part->empty()) continue;
        if (full.compare(pos, part->size(), *part) == 0
        &&  full.size() > pos + part->size() && full[pos + part->size()] == '_')
           {name += *part; name.push_back('.'); pos += part->size() + 1;}
       }
   std::string rest = full.substr(pos);

   if (kind == MetricKind::Counter && endsWith(rest, "_total"))
      rest.erase(rest.size() - 6);
   if      (endsWith(rest, "_seconds")) {unit = "s";  rest.erase(rest.size() - 8);}
   else if (endsWith(rest, "_bytes"))   {unit = "By"; rest.erase(rest.size() - 6);}
   else if (endsWith(rest, "_ratio"))   {unit = "1";  rest.erase(rest.size() - 6);}
   else if (rest == "seconds")          unit = "s";
   else if (rest == "bytes")            unit = "By";
   name += rest;
}
}

void OtelJsonSerializer::begin()
{
// Capture one scrape timestamp (nanoseconds since the Unix epoch) for every
// data point in this document.
//
   auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
   ts_.clear();
   appendValue(ts_, static_cast<std::uint64_t>(ns));

// A cumulative value counts from the start of the process.
//
   startTs_.clear();
   appendValue(startTs_, static_cast<std::uint64_t>(ProcessStartTime() * 1e9));

   firstResource_ = true;
   resourceOpen_  = false;
   prefix_.clear();
   subsystem_.clear();
   onResource_.clear();

   out_ += "{\"resourceMetrics\":[";
}

void OtelJsonSerializer::openResource(const std::string& scope,
                                      const std::vector<ConstLabel>* extra)
{
   if (!firstResource_) out_.push_back(',');
   firstResource_ = false;
   resourceOpen_  = true;
   firstMetric_   = true;

   out_ += "{\"resource\":{";
   bool any = false;
   auto attr = [&](const std::string& k, const std::string& v)
              {if (!any) out_ += "\"attributes\":[";
               else      out_.push_back(',');
               any = true;
               appendOtelAttr(out_, k, v);
              };
   bool haveService = false;
   for (auto& kv : resource_)
       {attr(kv.first, kv.second);
        if (kv.first == "service.name") haveService = true;
       }

// The global labels of the Collector are attributes of the resource, so the
// points do not repeat them. The program is the name of the service, when
// the caller gave one, and the role gets a name in the namespace of XRootD:
// an attribute which is not of the conventions needs a namespace.
//
   onResource_.clear();
   if (extra)
      for (auto& kv : *extra)
          {onResource_.push_back(kv.first);
           if (kv.first == "program" && haveService) continue;
           attr(kv.first == "role" ? std::string("xrootd.role") : kv.first,
                kv.second);
          }
   if (any) out_ += "]";

   out_ += "},\"scopeMetrics\":[{\"scope\":{\"name\":\"";
   appendJsonEscaped(out_, scope.empty() ? scope_ : scope);
   out_ += "\"},\"metrics\":[";
}

void OtelJsonSerializer::closeResource()
{
// Close: metrics(arr), ScopeMetrics.schemaUrl, scope obj, scopeMetrics(arr),
// ResourceMetrics.schemaUrl, RM(obj).
//
   out_ += "],\"schemaUrl\":\"";
   out_ += kOtelSchemaUrl;
   out_ += "\"}],\"schemaUrl\":\"";
   out_ += kOtelSchemaUrl;
   out_ += "\"}";
   resourceOpen_ = false;
}

void OtelJsonSerializer::beginResource(const std::string& scope,
                                       const std::vector<ConstLabel>& attrs)
{
   if (resourceOpen_) closeResource();
   openResource(scope, &attrs);
}

void OtelJsonSerializer::endResource()
{
   if (resourceOpen_) closeResource();
}

void OtelJsonSerializer::end()
{
   if (resourceOpen_) closeResource();
   out_ += "]}";   // resourceMetrics(arr), root(obj)
}

void OtelJsonSerializer::beginSubsystem(const std::string& prefix,
                                        const std::string& subsystem)
{
   prefix_    = prefix;
   subsystem_ = subsystem;
}

void OtelJsonSerializer::beginFamily(const std::string& fullName, MetricKind kind,
                                     const std::string& help)
{
   std::string name;
   const char* unit = nullptr;
   otelName(fullName, prefix_, subsystem_, kind, name, unit);

// Single-registry path (Collector::serialize): no beginResource() was called, so
// open the one resource block lazily using the constructor's scope/attributes.
//
   if (!resourceOpen_) openResource(scope_, nullptr);

   if (!firstMetric_) out_.push_back(',');
   firstMetric_ = false;
   kind_        = kind;
   firstPoint_  = true;

   out_ += "{\"name\":\"";
   appendJsonEscaped(out_, name);
   out_ += "\"";
   if (unit)
      {out_ += ",\"unit\":\"";
       out_ += unit;
       out_ += "\"";
      }
   if (!help.empty())
      {out_ += ",\"description\":\"";
       appendJsonEscaped(out_, help);
       out_ += "\"";
      }

   switch (kind)
         {case MetricKind::Counter:
             out_ += ",\"sum\":{\"aggregationTemporality\":2,"
                     "\"isMonotonic\":true,\"dataPoints\":[";
             break;
          case MetricKind::Histogram:
             out_ += ",\"histogram\":{\"aggregationTemporality\":2,"
                     "\"dataPoints\":[";
             break;
          case MetricKind::Summary:
             out_ += ",\"summary\":{\"dataPoints\":[";
             break;
          default:
             out_ += ",\"gauge\":{\"dataPoints\":[";
             break;
         }
}

void OtelJsonSerializer::endFamily()
{
   out_ += "]}}";   // dataPoints array, data field object, metric object
}

void OtelJsonSerializer::beginPoint(const SeriesLabels& labels)
{
   if (!firstPoint_) out_.push_back(',');
   firstPoint_ = false;

   out_ += "{\"attributes\":[";
   bool first = true;
   std::string buf;
   labels.forEachLabel([&](const std::string& k, const std::string& v)
                      {// An attribute without a value is absent, and a
                       // global label is on the resource already.
                       if (v.empty()) return;
                       for (const auto& r : onResource_) if (r == k) return;
                       if (!first) out_.push_back(',');
                       first = false;
                       // The status code is an integer in the conventions
                       if (k == "http_response_status_code" && !v.empty()
                       &&  v.find_first_not_of("0123456789") == std::string::npos)
                          {out_ += "{\"key\":\"http.response.status_code\","
                                   "\"value\":{\"intValue\":\"";
                           out_ += v;
                           out_ += "\"}}";
                           return;
                          }
                       appendOtelAttr(out_, otelAttrName(k, buf), v);
                      });
   out_ += "]";
}

void OtelJsonSerializer::endPoint(bool cumulative)
{
   if (cumulative)
      {out_ += ",\"startTimeUnixNano\":\"";
       out_ += startTs_;
       out_ += "\"";
      }
   out_ += ",\"timeUnixNano\":\"";
   out_ += ts_;
   out_ += "\"}";
}

void OtelJsonSerializer::series(const SeriesLabels& l, std::uint64_t v)
{
   beginPoint(l);
   out_ += ",\"asInt\":\"";
   appendValue(out_, v);
   out_ += "\"";
   endPoint(kind_ == MetricKind::Counter);
}

void OtelJsonSerializer::series(const SeriesLabels& l, std::int64_t v)
{
   beginPoint(l);
   out_ += ",\"asInt\":\"";
   appendValue(out_, v);
   out_ += "\"";
   endPoint(kind_ == MetricKind::Counter);
}

void OtelJsonSerializer::series(const SeriesLabels& l, double v)
{
   beginPoint(l);
   out_ += ",\"asDouble\":";
   appendJsonNumber(out_, v);
   endPoint(kind_ == MetricKind::Counter);
}

void OtelJsonSerializer::histogram(const std::string& /*fullName*/,
                                   const SeriesLabels& l, const HistogramData& d)
{
   beginPoint(l);

   out_ += ",\"count\":\"";
   appendValue(out_, d.cumulative.back());
   out_ += "\",\"sum\":";
   appendJsonNumber(out_, d.sum);

// OTLP bucketCounts are per-bucket, not cumulative; de-cumulate as we go. There
// are bounds.size()+1 of them (the trailing implicit +Inf bucket).
//
   out_ += ",\"bucketCounts\":[";
   std::uint64_t prev = 0;
   for (std::size_t i = 0; i < d.cumulative.size(); ++i)
       {if (i) out_.push_back(',');
        out_.push_back('"');
        appendValue(out_, d.cumulative[i] - prev);
        out_.push_back('"');
        prev = d.cumulative[i];
       }
   out_ += "],\"explicitBounds\":[";
   for (std::size_t i = 0; i < d.bounds.size(); ++i)
       {if (i) out_.push_back(',');
        appendJsonNumber(out_, d.bounds[i]);
       }
   out_ += "]";
   endPoint(true);
}

void OtelJsonSerializer::summary(const std::string& /*fullName*/,
                                 const SeriesLabels& l, const SummaryData& d)
{
// An OTLP SummaryDataPoint carries count, sum and quantileValues; we emit no
// quantiles (the array is omitted, which OTLP treats as empty).
//
   beginPoint(l);

   out_ += ",\"count\":\"";
   appendValue(out_, d.count);
   out_ += "\",\"sum\":";
   appendJsonNumber(out_, d.sum);
   out_ += ",\"timeUnixNano\":\"";
   out_ += ts_;
   out_ += "\"}";
}

/******************************************************************************/
/*                       M e t r i c S n a p s h o t                         */
/******************************************************************************/

void MetricSnapshot::put(const SeriesLabels& l, std::int64_t i, double d,
                         bool isDouble)
{
// The key is "name{labels}" (or "name" unlabelled), without the global labels
// of the registry: a reader names a series by its own labels only.
//
   values_[l.snapshotKey()] = Value{i, d, isDouble};
}

void MetricSnapshot::series(const SeriesLabels& l, std::uint64_t v)
{
   put(l, static_cast<std::int64_t>(v), static_cast<double>(v), false);
}

void MetricSnapshot::series(const SeriesLabels& l, std::int64_t v)
{
   put(l, v, static_cast<double>(v), false);
}

void MetricSnapshot::series(const SeriesLabels& l, double v)
{
   put(l, static_cast<std::int64_t>(v), v, true);
}

std::int64_t MetricSnapshot::getInt(const std::string& key,
                                    std::int64_t dflt) const
{
   auto it = values_.find(key);
   if (it == values_.end()) return dflt;
   return it->second.isDouble ? static_cast<std::int64_t>(it->second.d)
                              : it->second.i;
}

double MetricSnapshot::getDouble(const std::string& key, double dflt) const
{
   auto it = values_.find(key);
   if (it == values_.end()) return dflt;
   return it->second.isDouble ? it->second.d
                              : static_cast<double>(it->second.i);
}

bool MetricSnapshot::has(const std::string& key) const
{
   return values_.find(key) != values_.end();
}

/******************************************************************************/
/*                 C o l l e c t o r   R e g i s t r y                        */
/******************************************************************************/

// The process-wide directory is a leaked construct-on-first-use singleton: it
// must outlive every Collector, so it is intentionally never destroyed to
// avoid a static-destruction-order dependency when a Collector unregisters
// itself at process exit. The collectors which it makes are never destroyed
// for the same reason: a global object can update its metrics while the
// process exits.
//
CollectorRegistry& CollectorRegistry::instance()
{
   static CollectorRegistry* r = new CollectorRegistry();
   return *r;
}

Collector& GetCollector(const std::string& prefix)
{
   return CollectorRegistry::instance().collector(prefix);
}

Collector& CollectorRegistry::collector(const std::string& prefix)
{
   std::lock_guard<std::mutex> lk(mutex_);
   auto it = named_.find(prefix);
   if (it != named_.end()) return *it->second;

   Collector* c = new Collector(prefix);
   if (labelsSet_) c->setGlobalLabels(labels_);
   named_.emplace(prefix, c);
   collectors_.push_back(c);
   return *c;
}

bool CollectorRegistry::setGlobalLabels(std::vector<ConstLabel> labels)
{
   std::lock_guard<std::mutex> lk(mutex_);
   if (labelsSet_) return false;
   labelsSet_ = true;
   labels_    = std::move(labels);

   bool ok = true;
   for (auto& kv : named_) ok = kv.second->setGlobalLabels(labels_) && ok;
   return ok;
}

void CollectorRegistry::add(Collector& c)
{
   std::lock_guard<std::mutex> lk(mutex_);
   for (auto* p : collectors_) if (p == &c) return;
   collectors_.push_back(&c);
}

void CollectorRegistry::remove(Collector& c)
{
   std::lock_guard<std::mutex> lk(mutex_);
   for (auto it = collectors_.begin(); it != collectors_.end(); ++it)
       if (*it == &c) {collectors_.erase(it); return;}
}

std::vector<Collector*> CollectorRegistry::collectors()
{
   std::lock_guard<std::mutex> lk(mutex_);
   return collectors_;
}

Collector::~Collector()
{
   CollectorRegistry::instance().remove(*this);
}

/******************************************************************************/
/*                          s e r i a l i z e                                */
/******************************************************************************/

void CollectorRegistry::serialize(Serializer& s, const Collector::GroupFilter& filter)
{
   auto regs = collectors();
   s.begin();
   for (auto* r : regs)
       {s.beginResource(r->prefix(), r->globalLabels());
        r->serializeBody(s, filter);
        s.endResource();
       }
   s.end();
}

}
