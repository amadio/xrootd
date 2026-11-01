#include "XrdHttpMon.hh"
#include "XrdMetrics/XrdMetricsConfig.hh"
#include "XrdMetrics/XrdMetricsRegistry.hh"
#include "XrdSys/XrdSysError.hh"
#include "XrdXrootd/XrdXrootdGStream.hh"

#include <iostream>
#include <sstream>
#include <thread>

XrdSysError eDest(0, "HttpMon");

typedef std::array<std::array<XrdHttpMon::HttpInfo, XrdHttpMon::StatusCodes::sc_Count>, XrdHttpReq::ReqType::rtCount>
    StatsMatrix;

StatsMatrix XrdHttpMon::statsInfo{};

XrdXrootdGStream* XrdHttpMon::gStream = nullptr;
XrdMonRoll* XrdHttpMon::mrollP = nullptr;
std::chrono::seconds XrdHttpMon::flushPeriod{0};

bool XrdHttpMon::hasGStream = false;
bool XrdHttpMon::hasMonRoll = false;
bool XrdHttpMon::isInitialized = false;
std::atomic<XrdMetrics::HistogramFamily*> XrdHttpMon::stdDuration{nullptr};

XrdMetrics::Counter<std::uint64_t>* XrdHttpMon::verbMetric[XrdHttpReq::ReqType::rtCount] = {nullptr};
XrdMetrics::Counter<std::uint64_t>* XrdHttpMon::statusMetric[XrdHttpMon::StatusCodes::sc_Count] = {nullptr};

RAtomic_uint64_t XrdHttpMon::verbCounters[XrdHttpReq::ReqType::rtCount] = {0};
RAtomic_uint64_t XrdHttpMon::statusCounters[XrdHttpMon::StatusCodes::sc_Count] = {0};

// Combined schema for HTTP statistics
// This creates a JSON structure: {"httpReqStats": {...}, "httpStatusCodeStats": {...}}
std::vector<XrdMonRoll::Item> XrdHttpMon::statsSchema = {
// NOTE: Keep this mapping aligned to the XrdHttpReq enum
    XrdMonRoll::Item("request", XrdMonRoll::Item::Schema::begObject),
        XrdMonRoll::Item("Unknown",   verbCounters[0]),
        XrdMonRoll::Item("Malformed", verbCounters[1]),
        XrdMonRoll::Item("GET",       verbCounters[2]),
        XrdMonRoll::Item("HEAD",      verbCounters[3]),
        XrdMonRoll::Item("PUT",       verbCounters[4]),
        XrdMonRoll::Item("OPTIONS",   verbCounters[5]),
        XrdMonRoll::Item("PATCH",     verbCounters[6]),
        XrdMonRoll::Item("DELETE",    verbCounters[7]),
        XrdMonRoll::Item("PROPFIND",  verbCounters[8]),
        XrdMonRoll::Item("MKCOL",     verbCounters[9]),
        XrdMonRoll::Item("MOVE",      verbCounters[10]),
        XrdMonRoll::Item("POST",      verbCounters[11]),
        XrdMonRoll::Item("COPY",      verbCounters[12]),
    XrdMonRoll::Item("request", XrdMonRoll::Item::Schema::endObject),

// NOTE: Keep this mapping strictly aligned with StatusCodes enum XrdHttpMon::StatusCode
// The order and number of entries MUST match.
    XrdMonRoll::Item("response", XrdMonRoll::Item::Schema::begObject),
        XrdMonRoll::Item("http_100", statusCounters[sc_100]),
        XrdMonRoll::Item("http_200", statusCounters[sc_200]),
        XrdMonRoll::Item("http_201", statusCounters[sc_201]),
        XrdMonRoll::Item("http_202", statusCounters[sc_202]),
        XrdMonRoll::Item("http_206", statusCounters[sc_206]),
        XrdMonRoll::Item("http_207", statusCounters[sc_207]),
        XrdMonRoll::Item("http_302", statusCounters[sc_302]),
        XrdMonRoll::Item("http_307", statusCounters[sc_307]),
        XrdMonRoll::Item("http_400", statusCounters[sc_400]),
        XrdMonRoll::Item("http_401", statusCounters[sc_401]),
        XrdMonRoll::Item("http_403", statusCounters[sc_403]),
        XrdMonRoll::Item("http_404", statusCounters[sc_404]),
        XrdMonRoll::Item("http_405", statusCounters[sc_405]),
        XrdMonRoll::Item("http_409", statusCounters[sc_409]),
        XrdMonRoll::Item("http_416", statusCounters[sc_416]),
        XrdMonRoll::Item("http_423", statusCounters[sc_423]),
        XrdMonRoll::Item("http_500", statusCounters[sc_500]),
        XrdMonRoll::Item("http_502", statusCounters[sc_502]),
        XrdMonRoll::Item("http_504", statusCounters[sc_504]),
        XrdMonRoll::Item("http_507", statusCounters[sc_507]),
        XrdMonRoll::Item("OTHERS", statusCounters[sc_UNKNOWN]),
    XrdMonRoll::Item("response", XrdMonRoll::Item::Schema::endObject)
};

namespace {
// Label values for the request-method and response-status counter families.
// The order must stay aligned with XrdHttpReq::ReqType and XrdHttpMon::StatusCodes.
// A method which XrdHttp does not know, and a request line which it cannot
// read, are "_OTHER", as the semantic conventions say for http.request.method;
// the two have one series. The label names are the ones of the conventions.
const char* const verbLabels[XrdHttpReq::ReqType::rtCount] = {
    "_OTHER", "_OTHER", "GET", "HEAD", "PUT", "OPTIONS", "PATCH",
    "DELETE", "PROPFIND", "MKCOL", "MOVE", "POST", "COPY"};

const char* const codeLabels[XrdHttpMon::StatusCodes::sc_Count] = {
    "100", "200", "201", "202", "206", "207", "302", "307", "400", "401",
    "403", "404", "405", "409", "416", "423", "500", "502", "504", "507",
    "other"};
}

void XrdHttpMon::Initialize(XrdSysLogger *logP, XrdXrootdGStream *gStream, XrdMonRoll *mrollP) {
    eDest.logger(logP);
    XrdHttpMon::gStream = gStream;
    XrdHttpMon::mrollP = mrollP;

    if (gStream != nullptr){
        hasGStream = true;
        flushPeriod = std::chrono::seconds(gStream->GetAutoFlush());
    }

    if (mrollP != nullptr) {
        hasMonRoll = true;
        mrollP->Register(XrdMonRoll::AddOn, "http_plugin", statsSchema);
    }

    // Register the native HTTP request/response counters in the process-wide
    // registry so they reach the /metrics endpoint whether or not g-stream
    // monitoring is configured. The per-series handles are cached for the hot
    // path in Record().
    //
    auto& http = XrdMetrics::GetCollector("xrootd").subsystem("http");
    auto& requests = http.counterFamily<std::uint64_t>("requests_total", "HTTP requests by method", {"http_request_method"});
    for (int i = 0; i < XrdHttpReq::ReqType::rtCount; ++i)
        verbMetric[i] = &requests.labels({verbLabels[i]});

    auto& responses = http.counterFamily<std::uint64_t>("responses_total", "HTTP responses by status code", {"http_response_status_code"});
    for (int i = 0; i < StatusCodes::sc_Count; ++i)
        statusMetric[i] = &responses.labels({codeLabels[i]});

    // The standard metric of the OpenTelemetry semantic conventions for an
    // HTTP server (http.server.request.duration), with the name and the label
    // names which the conventions give for Prometheus, and the bucket bounds
    // which they advise. It exists only with "metrics.standard http_server".
    // A series is made at the first request with its label values.
    //
    if (XrdMetrics::Config::Instance().standardEnabled("http_server"))
        stdDuration = &XrdMetrics::GetCollector("").subsystem("http_server")
            .histogramFamily("request_duration_seconds",
                {0.005, 0.01, 0.025, 0.05, 0.075, 0.1, 0.25, 0.5, 0.75, 1,
                 2.5, 5, 7.5, 10},
                "Duration of HTTP server requests.",
                {"http_request_method", "url_scheme",
                 "http_response_status_code", "error_type",
                 "network_protocol_version"});

    isInitialized = true;
}

// The duration goes from the first data of the request to its end, with the
// body of the response sent. The labels follow the conventions:
//
// - http_request_method: the method; "_OTHER" for a method which XrdHttp does
//   not know, and for a request line which it cannot read.
// - url_scheme: "http" or "https".
// - http_response_status_code: the last final status which was sent; empty if
//   the request ended without one.
// - error_type: empty for a request without error. For a status of 500 or
//   above, the status. "network_error" if the response could not be sent,
//   and "no_response" if the request ended without a status (the client
//   closed the connection). A status of 4xx is not an error of the server.
// - network_protocol_version: "1.0" or "1.1"; empty if not known.
//
// The handles are in a table, so the lookup takes no lock after the first
// request with a set of label values. A status which has no place in the
// table (StatusCodes) takes the lookup of the family each time.
//
void XrdHttpMon::ObserveDuration(XrdMetrics::HistogramFamily &fam,
                                 const XrdHttpReq &req, bool https)
{
    static const char* const methods[XrdHttpReq::ReqType::rtCount] = {
        "_OTHER", "_OTHER", "GET", "HEAD", "PUT", "OPTIONS", "PATCH",
        "DELETE", "PROPFIND", "MKCOL", "MOVE", "POST", "COPY"};
    static const char* const versions[3] = {"", "1.0", "1.1"};
    enum {errNone, errNet, errNoResp, errCount};
    static std::atomic<XrdMetrics::Histogram*>
        cache[XrdHttpReq::ReqType::rtCount][sc_Count][2][3][errCount];

    // A reset of a request which did not start, or which has no complete
    // request line and got no response, is not a request.
    if (req.startTime == std::chrono::steady_clock::time_point::min()) return;
    if (req.request < 0 || req.request >= XrdHttpReq::ReqType::rtCount) return;
    if (req.monCode < 0 && !req.headerok) return;

    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - req.startTime).count();

    const int code = req.monCode;
    const int err  = code < 0 ? errNoResp
                   : req.monNetErr ? errNet : errNone;
    const int ver  = req.httpVersion >= 0 && req.httpVersion < 3 ? req.httpVersion : 0;
    const StatusCodes sc = code < 0 ? sc_UNKNOWN : ToStatusCode(code);

    auto lookup = [&]() -> XrdMetrics::Histogram& {
        const std::string status = code < 0 ? std::string() : std::to_string(code);
        const std::string error  = err == errNet    ? "network_error"
                                 : err == errNoResp ? "no_response"
                                 : code >= 500      ? status : std::string();
        return fam.labels({methods[req.request], https ? "https" : "http",
                           status, error, versions[ver]});
    };

    if (sc == sc_UNKNOWN && code >= 0) {lookup().observe(seconds); return;}

    auto &slot = cache[req.request][sc][https ? 1 : 0][ver][err];
    XrdMetrics::Histogram *h = slot.load(std::memory_order_acquire);
    if (!h) {
        h = &lookup();
        slot.store(h, std::memory_order_release);
    }
    h->observe(seconds);
}

void XrdHttpMon::Report() {
    std::string json = GetMonitoringJson();
    if (!gStream->Insert(json.c_str(), json.size() + 1)) {
        eDest.Emsg("HttpMon", "Gstream Buffer Rejected");
    }
}

void* XrdHttpMon::Start(void*) {
    while (true) {
        std::this_thread::sleep_for(flushPeriod);
        Report();
    }
}

void XrdHttpMon::Record(XrdHttpReq &req, int code)
{
    // Early return if monitoring is not enabled.
    if (!isInitialized) return;

    // Only record once we have a "final" (>= 200) response code. 100-Continue is interim.
    if (code < 200) return;

    std::chrono::steady_clock::duration duration{};
    if (hasGStream) {
        const auto now = std::chrono::steady_clock::now();
        duration = now - req.startTime;
    }

    StatusCodes statusCode = ToStatusCode(code);
    XrdHttpMonState st = req.monState;
    req.monCode = code;

    if (req.request >= XrdHttpReq::ReqType::rtCount || req.request < 0) {
        eDest.Emsg("Record", "ERROR: Record called with invalid request type");
        return;
    }

    switch (st) {
        case XrdHttpMonState::NEW:
            RecordGStreamCount(req.request, statusCode);
            RecordMetricVerb(req.request);
            req.monState = XrdHttpMonState::ACTIVE;
            return;

        case XrdHttpMonState::ACTIVE:
            RecordGStreamSuccess(req.request, statusCode, duration);
            RecordMetricStatus(statusCode);
            req.monState = XrdHttpMonState::DONE;
            return;

        case XrdHttpMonState::ERR_NET:
            req.monNetErr = true;
            RecordGStreamErrNet(req.request, statusCode, duration);
            RecordMetricStatus(statusCode);
            req.monState = XrdHttpMonState::DONE;
            return;

        case XrdHttpMonState::ERR_PROT:
            RecordGStreamErrProt(req.request, statusCode, duration);
            RecordMetricStatus(statusCode);
            req.monState = XrdHttpMonState::DONE;
            return;

        case XrdHttpMonState::DONE:
            eDest.Emsg("Record", "ERROR: Record called after state was set to DONE");
            return;
    }
}

void XrdHttpMon::RecordCount(XrdHttpReq::ReqType op, StatusCodes sc) {
    auto& info = statsInfo[op][sc];
    info.count++;
}

void XrdHttpMon::RecordSuccess(XrdHttpReq::ReqType op, StatusCodes sc, std::chrono::steady_clock::duration duration) {
    auto& info = statsInfo[op][sc];
    info.success++;
    info.duration_us += std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
}

void XrdHttpMon::RecordErrProt(XrdHttpReq::ReqType op, StatusCodes sc, std::chrono::steady_clock::duration duration) {
    auto& info = statsInfo[op][sc];
    info.error_xrootd++;
    info.duration_us += std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
}

void XrdHttpMon::RecordErrNet(XrdHttpReq::ReqType op, StatusCodes sc, std::chrono::steady_clock::duration duration) {
    auto& info = statsInfo[op][sc];
    info.error_network++;
    info.duration_us += std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
}

//  This creates a json with the following format:
//  http_GET_200 = {count: <>, bytes: <>, duration: <>}
std::string XrdHttpMon::GetMonitoringJson() {
    std::ostringstream oss;
    oss << "{";

    bool first = true;
    for (size_t op = 0; op < XrdHttpReq::ReqType::rtCount; ++op) {
        std::string opName = GetOperationString(static_cast<XrdHttpReq::ReqType>(op));
        for (size_t sc = 0; sc < StatusCodes::sc_Count; ++sc) {
            auto& info = statsInfo[op][sc];

            uint64_t total_count = info.count;
            if (total_count == 0) continue;

            uint64_t error_count_network = info.error_network;
            uint64_t error_count_xrootd = info.error_xrootd;
            uint64_t success_count = info.success;
            double duration_us = std::chrono::duration<double>(std::chrono::microseconds(static_cast<uint64_t>(info.duration_us))).count();

            std::string key = "HTTP_" + opName + "_" + GetStatusCodeString(static_cast<StatusCodes>(sc));

            if (!first) oss << ",";
            first = false;

            oss << "\"" << key << "\":{";
            oss << "\"count\":" << total_count << ",";
            oss << "\"errors_network\":" << error_count_network << ",";
            oss << "\"errors_xrootd\":" << error_count_xrootd << ",";
            oss << "\"success\":" << success_count << ",";
            oss << "\"duration_seconds\":" << duration_us;
            oss << "}";
        }
    }

    oss << "}";
    return oss.str();
}

std::string XrdHttpMon::GetOperationString(XrdHttpReq::ReqType op) {
    switch (op) {
        case XrdHttpReq::ReqType::rtDELETE:
            return "DELETE";
        case XrdHttpReq::ReqType::rtHEAD:
            return "HEAD";
        case XrdHttpReq::ReqType::rtGET:
            return "GET";
        case XrdHttpReq::ReqType::rtMKCOL:
            return "MKCOL";
        case XrdHttpReq::ReqType::rtMOVE:
            return "MOVE";
        case XrdHttpReq::ReqType::rtOPTIONS:
            return "OPTIONS";
        case XrdHttpReq::ReqType::rtPROPFIND:
            return "PROPFIND";
        case XrdHttpReq::ReqType::rtPUT:
            return "PUT";
        case XrdHttpReq::ReqType::rtCOPY:
            return "COPY";
        case XrdHttpReq::ReqType::rtMalformed:
            return "Malformed";
        default:
            return "UNKNOWN";
    }
}

std::string XrdHttpMon::GetStatusCodeString(StatusCodes sc) {
    switch (sc) {
        case sc_100:
            return "100";
        case sc_200:
            return "200";
        case sc_201:
            return "201";
        case sc_202:
            return "202";
        case sc_206:
            return "206";
        case sc_207:
            return "207";
        case sc_302:
            return "302";
        case sc_307:
            return "307";
        case sc_400:
            return "400";
        case sc_401:
            return "401";
        case sc_403:
            return "403";
        case sc_404:
            return "404";
        case sc_405:
            return "405";
        case sc_409:
            return "409";
        case sc_416:
            return "416";
        case sc_423:
            return "423";
        case sc_500:
            return "500";
        case sc_502:
            return "502";
        case sc_504:
            return "504";
        case sc_507:
            return "507";
        default:
            return "UNKNOWN";
    }
}

XrdHttpMon::StatusCodes XrdHttpMon::ToStatusCode(int code) {
    switch (code) {
        case 100:
            return sc_100;
        case 200:
            return sc_200;
        case 201:
            return sc_201;
        case 202:
            return sc_202;
        case 206:
            return sc_206;
        case 207:
            return sc_207;
        case 302:
            return sc_302;
        case 307:
            return sc_307;
        case 400:
            return sc_400;
        case 401:
            return sc_401;
        case 403:
            return sc_403;
        case 404:
            return sc_404;
        case 405:
            return sc_405;
        case 409:
            return sc_409;
        case 416:
            return sc_416;
        case 423:
            return sc_423;
        case 500:
            return sc_500;
        case 502:
            return sc_502;
        case 504:
            return sc_504;
        case 507:
            return sc_507;
        default:
            return sc_UNKNOWN;
    }
}
