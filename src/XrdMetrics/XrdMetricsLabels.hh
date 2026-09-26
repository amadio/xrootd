#ifndef __XRDMETRICS_LABELS_HH__
#define __XRDMETRICS_LABELS_HH__
/******************************************************************************/
/*                                                                            */
/*                   X r d M e t r i c s L a b e l s . h h                    */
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

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

//-----------------------------------------------------------------------------
//! Label model for the metrics module. Labels come in three tiers with very
//! different mutation profiles, and the storage layout follows that:
//!
//!  - Variable label *names* are fixed per metric family and identical across
//!    every series in it. They live once in a LabelSchema owned by the family.
//!  - Const labels (registry-global plus per-family) are name and value, fixed
//!    at construction and immutable forever.
//!  - Variable label *values* are the only thing that differs between series and
//!    the only thing a dynamic lookup keys on (see LabelValues).
//!
//! Because everything that feeds a series' label rendering is immutable once the
//! series exists, SeriesLabels builds its Prometheus text prefix exactly once
//! and never invalidates it; a scrape only appends the changing value after it.
//-----------------------------------------------------------------------------

namespace XrdMetrics
{
//! A fixed (name,value) label, e.g. a registry-global instance label.
using ConstLabel = std::pair<std::string, std::string>;

/******************************************************************************/
/*                         L a b e l S c h e m a                              */
/******************************************************************************/

//! Ordered, immutable variable-label names. One per family, shared by all of
//! its series. Declared order is canonical, so per-series value lookup is
//! positional and needs no per-call sorting.

class LabelSchema
{
public:
         LabelSchema() = default;
explicit LabelSchema(std::vector<std::string> names) : names_(std::move(names)) {}

std::size_t                     size()  const noexcept { return names_.size(); }
const std::vector<std::string>& names() const noexcept { return names_; }

private:
std::vector<std::string> names_;
};

/******************************************************************************/
/*                        L a b e l C o n t e x t                            */
/******************************************************************************/

//! Immutable label bundle shared by every series of a family; owned by the
//! family. global points at the registry-wide const labels, by reference. A
//! series caches them in its text prefix, so Collector::setGlobalLabels()
//! builds the prefix of each series again when it replaces them.

struct LabelContext
{
const std::vector<ConstLabel>* global = nullptr; // registry-wide, by reference
std::vector<ConstLabel>        constLabels;       // family-level const labels
LabelSchema                    schema;            // variable label names

//! True if the family has a label with this name, const or variable. A label
//! name can be in a series only one time (Prometheus refuses a scrape with a
//! name two times), and a label of the family is more specific than a global
//! one. Thus a series does not get a global label which its family has too.
bool hasLabel(const std::string& name) const
{
   for (auto& kv : constLabels)   if (kv.first == name) return true;
   for (auto& n : schema.names()) if (n == name)        return true;
   return false;
}
};

/******************************************************************************/
/*                         L a b e l V a l u e s                             */
/******************************************************************************/

//! A series' variable label values, in schema order. This tuple is the series
//! identity and the key of the family's child cache.

struct LabelValues
{
std::vector<std::string> v;

bool operator==(const LabelValues& o) const noexcept { return v == o.v; }
};

//! FNV-1a hash over the value tuple, with a delimiter between elements so that
//! {"ab","c"} and {"a","bc"} do not collide.

struct LabelValuesHash
{
std::size_t operator()(const LabelValues& lv) const noexcept
{
   std::uint64_t h = 1469598103934665603ull;
   auto mix = [&](unsigned char c){ h ^= c; h *= 1099511628211ull; };
   for (const auto& s : lv.v)
       {for (unsigned char c : s) mix(c);
        mix(0xff);
       }
   return static_cast<std::size_t>(h);
}
};

/******************************************************************************/
/*                        S e r i e s L a b e l s                            */
/******************************************************************************/

//! The per-series label holder. It caches the immutable Prometheus text prefix
//! (everything that precedes the value, e.g. name{a="1",b="2"} with a trailing
//! space) for the hot scrape path, and exposes the live tiers structurally via
//! forEachLabel() for the other (JSON/XML/OTel) serializers, which escape
//! differently and so cannot share the cached string.

class SeriesLabels
{
public:

//! @param ctx        the family's immutable label context.
//! @param metricName the resolved full metric name (prefix_subsystem_metric).
//! @param vals       this series' variable label values, in schema order.
SeriesLabels(const LabelContext& ctx, const std::string& metricName,
             LabelValues vals);

//! Bytes that precede the value in the text exposition format.
const std::string& prometheusPrefix() const noexcept { return prefix_; }

//! Build the cached prefix again, after the global labels of the registry
//! changed. Not safe while another thread serializes the series: see
//! Collector::setGlobalLabels().
void rebuildPrefix(const std::string& metricName)
        {prefix_.clear(); buildPrefix(metricName);}

//! The key of the series in a MetricSnapshot: the text prefix without the
//! global labels and without the last space, e.g. name{a="1"}. The global
//! labels are different in each process (program, role, metrics.label), and a
//! reader of a snapshot names a series without them.
std::string snapshotKey() const;

//! This series' variable label values, in schema order.
const LabelValues& values() const noexcept { return values_; }

//! Visit every label (global const, family const, then variable) in order,
//! passing raw, unescaped name/value to f. A global label which the family has
//! too is left out (see LabelContext::hasLabel). Format-agnostic: each serializer
//! escapes as its format requires.
template <class F>
void forEachLabel(F&& f) const
{
   if (ctx_->global)
      for (auto& kv : *ctx_->global)
          if (!ctx_->hasLabel(kv.first))            f(kv.first, kv.second);
   for (auto& kv : ctx_->constLabels)               f(kv.first, kv.second);
   const auto& n = ctx_->schema.names();
   for (std::size_t i = 0; i < n.size(); ++i)        f(n[i], values_.v[i]);
}

private:

void buildPrefix(const std::string& metricName);
void render(std::string& out, const std::string& metricName,
            bool withGlobal) const;

const LabelContext* ctx_;
LabelValues         values_;
std::string         prefix_;   // cached; built again by rebuildPrefix()
};

/******************************************************************************/
/*                            H e l p e r s                                  */
/******************************************************************************/

//! Join two name parts with an underscore, skipping empty parts.
std::string joinName(const std::string& a, const std::string& b);

//! Validate a Prometheus metric name ([a-zA-Z_:][a-zA-Z0-9_:]*).
bool validMetricName(const std::string& name);

//! Validate a Prometheus label name ([a-zA-Z_][a-zA-Z0-9_]*).
bool validLabelName(const std::string& name);
}
#endif
