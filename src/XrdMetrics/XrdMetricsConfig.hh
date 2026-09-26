#ifndef __XRDMETRICS_CONFIG_HH__
#define __XRDMETRICS_CONFIG_HH__
/******************************************************************************/
/*                                                                            */
/*                  X r d M e t r i c s C o n f i g . h h                     */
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

#include <set>
#include <string>
#include <vector>

#include "XrdMetrics/XrdMetricsLabels.hh"   // ConstLabel

class XrdOucGatherConf;
class XrdSysError;

//-----------------------------------------------------------------------------
//! Process-wide metrics configuration, parsed from the server config file's
//! metrics.* directives. It is loaded once, early, by the server core (before
//! any subsystem registers a family) so the global labels it carries can be
//! frozen onto the default registry in time; the metrics exporter plugin then
//! reads the same settings rather than parsing the file again.
//!
//! Two concerns live here: registry-level settings that apply no matter how
//! metrics leave the process (constant global labels, per-subsystem
//! enable/disable) and exporter settings (served path, push destinations and
//! intervals). Disabling a subsystem is a *serialize-time* filter, not a
//! registration-time one: the counters still update cheaply; they are simply
//! omitted from output (see subsystemEnabled).
//-----------------------------------------------------------------------------

namespace XrdMetrics
{
class Config
{
public:

// Collector-level settings ---------------------------------------------------

bool                  enabled = true;     // master switch (metrics.enable)
std::set<std::string> disabledSubsys;     // groups explicitly turned off
std::set<std::string> enabledSubsys;      // if non-empty, the only groups on
std::set<std::string> standardGroups{"process"}; // metrics.standard
std::vector<ConstLabel> userLabels;       // metrics.label k v (repeatable)
std::string           role;               // all.role (a global-label source)

// Computed global labels (program/role/user) after ApplyGlobalLabels(); also
// returned by buildGlobalLabels().
std::vector<ConstLabel> globalLabels;

// Exporter settings ---------------------------------------------------------

std::string path     = "/metrics";        // served request path
std::string instance;                     // instance label (empty => hostname)
std::string pushURL;                       // Pushgateway base URL ("" => off)
std::string pushJob  = "xrootd";          // Pushgateway job label
int         pushEvery = 30;               // Pushgateway push period (seconds)
std::string otelURL;                       // OTLP/HTTP metrics URL ("" => off)
int         otelEvery = 30;               // OTLP push period (seconds)
int         scrapeTTL = 10;              // cached scrape body lifetime (s); 0 = disabled
int         scrapeRateLimit = 100;       // max scrapes per second; 0 = unlimited

// Scrape endpoint authentication settings (metrics.requireauth / metrics.authtoken /
// metrics.authpassword). When any of these is set, each request to /metrics must
// present a matching credential or hold a valid TLS client certificate.
//
bool        requireAuth{false};          // if true, require cert or secret
std::string authToken;                   // Bearer token shared secret ("" = disabled)
std::string authPassword;                // HTTP Basic Auth password  ("" = disabled)

//! The process-wide instance, shared by the core load and the exporter.
static Config& Instance();

//! The metrics.* (and all.role) directives gathered from the config file.
static const char *DirectiveList();

//! Gather and parse the config file once (idempotent). Safe to call from the
//! core early load and, as a fallback, from the exporter when loaded
//! standalone. The global labels are set later (see ApplyGlobalLabels).
void Load(const char *cfgfn, XrdSysError *log);

//! Build the global labels and set them on the collectors of the process
//! (CollectorRegistry::setGlobalLabels). The daemon calls this one time at the
//! end of its initialization, after all the plugins load: the role comes from
//! XRDROLE, which the file system or the cluster manager exports.
//! A second call does nothing.
//! @return false if the labels were not set (see the registry).
bool ApplyGlobalLabels(XrdSysError *log);

//! Fold the recognised directives from an already-gathered conf into *this.
//! Exposed for unit tests, which drive a conf via useData() without a file.
void parse(XrdOucGatherConf &conf);

//! Compose the global labels from the program name (XRDPROG), the role, and the
//! user labels, with user labels overriding the auto-seeded ones by key.
std::vector<ConstLabel> buildGlobalLabels() const;

//! Whether a subsystem (registry group) should be emitted: the master switch,
//! then the deny set, then the allow set (when non-empty).
bool subsystemEnabled(const std::string &subsystem) const;

//! The attributes of the OTLP resource of this daemon, by the semantic
//! conventions for a service:
//!
//!   service.name         the program (XRDPROG), "xrootd" or "cmsd": the same
//!                        for all instances of the service
//!   service.namespace    the site name (all.sitename, XRDSITE), if it is set
//!   service.instance.id  metrics.instance if it is set; else the host name
//!                        with the port, and the instance name (-n) if it is
//!                        not "anon". It is unique in the namespace and the
//!                        same after a restart.
//!   service.version      the version given
//!   host.name            the host name which the daemon uses (XRDHOST)
//!
//! The daemon exports the variables in its configuration, so call this after
//! it. CollectorRegistry::serialize() adds the global labels to the resource.
std::vector<ConstLabel> otelResource(const std::string &version) const;

//! Whether a group of metrics with standard names is on (metrics.standard).
//! A group is a set of metrics which follow a convention of another project,
//! for example "http_server" for the HTTP server metrics of the OpenTelemetry
//! semantic conventions. Its metrics are on the collector without prefix.
//!
//! This is not a filter of the output, as subsystemEnabled() is. A component
//! asks one time, when it registers its metrics, and makes the metrics of a
//! group only if the group is on. With the group off, the component keeps a
//! null pointer and does no measurement, so the group has no cost on the
//! request path. The configuration must be loaded before (see Load).
bool standardEnabled(const std::string &group) const;

//! Build the per-instance Pushgateway URL:
//!   <base>/metrics/job/<job>/instance/<instance>
//! A single trailing slash on the base is trimmed so the path is well formed.
static std::string PushgatewayURL(const std::string &base,
                                  const std::string &job,
                                  const std::string &instance);

private:
void setUserLabel(const std::string &key, const std::string &val);

bool loaded_  = false;
bool applied_ = false;
};
}
#endif
