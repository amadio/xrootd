#ifndef __XRDMETRICS_FAMILY_HH__
#define __XRDMETRICS_FAMILY_HH__
/******************************************************************************/
/*                                                                            */
/*                   X r d M e t r i c s F a m i l y . h h                    */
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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "XrdMetrics/XrdMetricsInstrument.hh"
#include "XrdMetrics/XrdMetricsLabels.hh"
#include "XrdMetrics/XrdMetricsSerializer.hh"

//-----------------------------------------------------------------------------
//! A metric family: one name, one help string, one type, and a set of series
//! keyed by their variable label values. The family owns a two-tier child
//! cache. The first time a label combination is seen it is created under a
//! short write lock; thereafter the caller caches the returned handle and hits
//! it lock-free forever. Scraping snapshots child pointers under a brief read
//! lock and serializes outside it, so a scrape never blocks metric producers.
//!
//! A family can remove a series (removeSeries, sweepSeries). A scrape which
//! runs at the same time keeps the series alive until it ends. A producer does
//! not: a handle to a removed series is invalid. Thus, remove a series only
//! when no thread holds a handle to it. The *Series functions of Subsystem
//! return a handle for one statement, so a caller which uses only these
//! functions, from the thread which also removes, is safe.
//-----------------------------------------------------------------------------

namespace XrdMetrics
{
/******************************************************************************/
/*                             I F a m i l y                                 */
/******************************************************************************/

//! Type-erased family interface so the registry can hold counters and gauges
//! together and drive any serializer over them.

class IFamily
{
public:
virtual ~IFamily() = default;
virtual void serialize(Serializer& s) const = 0;

//! Build the cached label text of each series again, after the global labels
//! of the registry changed (see Collector::setGlobalLabels).
virtual void relabel() = 0;

//! Remove each series which has all the labels of match, with the same
//! values. A family which does not have one of the label names removes
//! nothing. Only variable labels count.
//! @return the number of series removed.
virtual std::size_t removeSeries(const std::vector<ConstLabel>& match)
                                {(void)match; return 0;}

//! Remove each series which had no lookup (labels(), or a *Series function of
//! Subsystem) since the last call. The first call removes nothing which had a
//! lookup since the family exists. Do not use this for a family whose handles
//! the callers keep: a kept handle gives no lookup.
//! @return the number of series removed.
virtual std::size_t sweepSeries() {return 0;}
};

/******************************************************************************/
/*                         S e r i e s C a c h e                             */
/******************************************************************************/

//! The series of one family, by their variable label values, with the
//! overflow series for the label values past the cardinality cap. The three
//! kinds of family with stored values share it.
//!
//! @tparam Child  Counter<T>, Gauge<T>, Histogram or Summary.

template <class Child>
class SeriesCache
{
public:

//! @param maxKids  cardinality cap; 0 means unlimited.
explicit SeriesCache(std::size_t maxKids) : maxKids_(maxKids) {}

//! Get the series of key, and make it with make(key) at the first lookup.
//! make returns a std::unique_ptr<Child>. Past the cap, the result is the
//! overflow series, made with make(overflow key).
template <class Make>
Child& get(LabelValues key, Make&& make)
{
   {std::shared_lock<std::shared_mutex> rd(mutex_);
    auto it = children_.find(key);
    if (it != children_.end()) return it->second.touch(sweep_);
   }

   std::unique_lock<std::shared_mutex> wr(mutex_);
   auto it = children_.find(key);                       // re-check under write
   if (it != children_.end()) return it->second.touch(sweep_);

   if (maxKids_ && children_.size() >= maxKids_)
      {if (!overflow_)
          {LabelValues over;
           over.v.assign(key.v.size(), "__over_cardinality_limit__");
           overflow_ = make(over);
          }
       return *overflow_;
      }

   std::shared_ptr<Child> child = make(key);
   Child& ref = *child;
   children_.try_emplace(std::move(key), std::move(child),
                         sweep_.load(std::memory_order_relaxed));
   return ref;
}

//! Collect the series under a short read lock, so serialization outside the
//! lock does not block the producers. The result shares the ownership, so a
//! series which is removed during the serialization stays valid.
std::vector<std::shared_ptr<const Child>> collect() const
{
   std::shared_lock<std::shared_mutex> rd(mutex_);
   std::vector<std::shared_ptr<const Child>> out;
   out.reserve(children_.size() + (overflow_ ? 1 : 0));
   for (auto& kv : children_) out.push_back(kv.second.child);
   if (overflow_) out.push_back(overflow_);
   return out;
}

void relabel(const std::string& name)
{
   std::unique_lock<std::shared_mutex> wr(mutex_);
   for (auto& kv : children_) kv.second.child->relabel(name);
   if (overflow_) overflow_->relabel(name);
}

//! Remove each series for which pred(values) is true. The overflow series
//! stays: its count has no other place.
template <class Pred>
std::size_t removeIf(Pred&& pred)
{
   std::unique_lock<std::shared_mutex> wr(mutex_);
   std::size_t n = 0;
   for (auto it = children_.begin(); it != children_.end(); )
       if (pred(it->first)) {it = children_.erase(it); n++;}
          else ++it;
   return n;
}

//! Remove each series which had no lookup since the last sweep.
std::size_t sweep()
{
   std::unique_lock<std::shared_mutex> wr(mutex_);
   const std::uint32_t now = sweep_.load(std::memory_order_relaxed);
   std::size_t n = 0;
   for (auto it = children_.begin(); it != children_.end(); )
       if (it->second.used.load(std::memory_order_relaxed) != now)
          {it = children_.erase(it); n++;}
          else ++it;
   sweep_.store(now + 1, std::memory_order_relaxed);
   return n;
}

private:

//! A series and the number of the sweep period of its last lookup.
struct Entry
{
Entry(std::shared_ptr<Child> c, std::uint32_t now)
     : child(std::move(c)), used(now) {}

Child& touch(const std::atomic<std::uint32_t>& sweep)
{
   used.store(sweep.load(std::memory_order_relaxed), std::memory_order_relaxed);
   return *child;
}

std::shared_ptr<Child>     child;
std::atomic<std::uint32_t> used;
};

std::size_t maxKids_;

mutable std::shared_mutex mutex_;
std::unordered_map<LabelValues, Entry, LabelValuesHash> children_;
std::shared_ptr<Child>     overflow_;
std::atomic<std::uint32_t> sweep_{0};   // number of the current sweep period
};

namespace detail
{
//! The predicate of IFamily::removeSeries for a family with this schema: true
//! for the label values which have all the labels of match. Null if the
//! schema does not have one of the names, or if match is empty.
inline std::function<bool(const LabelValues&)>
matchLabels(const LabelSchema& schema, const std::vector<ConstLabel>& match)
{
   std::vector<std::pair<std::size_t, std::string>> want;
   const auto& names = schema.names();
   for (const auto& kv : match)
       {std::size_t i = 0;
        while (i < names.size() && names[i] != kv.first) i++;
        if (i == names.size()) return nullptr;
        want.emplace_back(i, kv.second);
       }
   if (want.empty()) return nullptr;
   return [want = std::move(want)](const LabelValues& vals)
          {for (const auto& w : want)
               if (vals.v[w.first] != w.second) return false;
           return true;
          };
}
}

/******************************************************************************/
/*                        L a b e l e d F a m i l y                          */
/******************************************************************************/

//! @tparam Child  Counter<T> or Gauge<T>.

template <class Child>
class LabeledFamily : public IFamily
{
public:

//! @param fullName resolved name (prefix_subsystem_metric), embedded in every
//!                 series prefix.
//! @param ctx      immutable label context shared by all series.
//! @param help     family HELP text.
//! @param maxKids  cardinality cap; 0 means unlimited. Label combinations past
//!                 the cap fold into a single overflow series rather than
//!                 growing the series count without bound.
LabeledFamily(std::string fullName, LabelContext ctx, std::string help,
              std::size_t maxKids = 0)
             : name_(std::move(fullName)), help_(std::move(help)),
               ctx_(std::move(ctx)), children_(maxKids) {}

//! Positional lookup; vals order matches the schema. Returns a stable handle
//! the caller should cache. This is the only locked step on the update path,
//! amortized to once per call site.
Child& labels(std::vector<std::string> vals)
{
   LabelValues key{std::move(vals)};

   // Normalize to the schema arity so the cached prefix and forEachLabel can
   // walk names and values in lockstep: missing values become empty, extras
   // are dropped. The argument is meant to be positional in schema order.
   key.v.resize(ctx_.schema.size());

   return children_.get(std::move(key), [this](const LabelValues& k)
          {return std::make_unique<Child>(SeriesLabels(ctx_, name_, k));});
}


//! The full metric name (prefix_subsystem_metric).
const std::string& name() const noexcept { return name_; }

void serialize(Serializer& s) const override
{
   s.beginFamily(name_, Child::kind(), help_);
   for (const auto& c : children_.collect()) s.series(c->labels(), c->value());
   s.endFamily();
}

void relabel() override { children_.relabel(name_); }

std::size_t removeSeries(const std::vector<ConstLabel>& match) override
{
   auto pred = detail::matchLabels(ctx_.schema, match);
   return pred ? children_.removeIf(pred) : 0;
}

std::size_t sweepSeries() override { return children_.sweep(); }

private:

std::string  name_;
std::string  help_;
LabelContext ctx_;       // the series point into it: declared before them
SeriesCache<Child> children_;
};

/******************************************************************************/
/*                       O b s e r v e d F a m i l y                         */
/******************************************************************************/

//! A read-only metric family whose series values are produced by reader
//! functions called at scrape time, rather than stored as atomics. Use it to
//! expose values that some other subsystem owns and updates (e.g. a scheduler
//! thread count, a getrusage figure, or an existing protocol counter) without
//! making the metric the source of truth. Readers must be cheap and
//! thread-safe; they run while the registry is being serialized.
//!
//! A family may hold several series distinguished by their variable label
//! values (in schema order); add them with add(). For an unlabelled metric,
//! add a single series with empty values.
//!
//! @tparam T  the value type (uint64_t, int64_t or double) selecting the
//!            Serializer::series overload, hence the exposition numeric type.

template <class T>
class ObservedFamily : public IFamily
{
public:
ObservedFamily(std::string fullName, MetricKind kind, std::string help,
               LabelContext ctx)
              : name_(std::move(fullName)), help_(std::move(help)), kind_(kind),
                ctx_(std::move(ctx)) {}

         ObservedFamily(const ObservedFamily&) = delete;  // series_ point at ctx_
ObservedFamily& operator=(const ObservedFamily&) = delete;

//! Add a series. values are the variable label values in schema order; reader
//! produces the value at scrape time. Returns *this for chaining.
ObservedFamily& add(std::vector<std::string> values, std::function<T()> reader)
{
   LabelValues v{std::move(values)};
   v.v.resize(ctx_.schema.size());     // normalize to the schema arity
   series_.push_back(Series{SeriesLabels(ctx_, name_, std::move(v)),
                            std::move(reader)});
   return *this;
}

void serialize(Serializer& s) const override
{
   s.beginFamily(name_, kind_, help_);
   for (const Series& sr : series_) s.series(sr.labels, sr.reader());
   s.endFamily();
}

void relabel() override
{
   for (Series& sr : series_) sr.labels.rebuildPrefix(name_);
}

const std::string& name() const noexcept { return name_; }

private:
struct Series
      {SeriesLabels       labels;
       std::function<T()> reader;
      };

std::string         name_;
std::string         help_;
MetricKind          kind_;
LabelContext        ctx_;       // owns the labels every Series points into
std::vector<Series> series_;
};

/******************************************************************************/
/*                      H i s t o g r a m F a m i l y                        */
/******************************************************************************/

//! A family of cumulative histograms sharing one set of bucket bounds, keyed by
//! variable label values. Mirrors LabeledFamily's two-tier child cache but its
//! children take the bounds at construction and serialize as _bucket/_sum/_count.

class HistogramFamily : public IFamily
{
public:
HistogramFamily(std::string fullName, LabelContext ctx, std::vector<double> bounds,
                std::string help, std::size_t maxKids = 0)
               : name_(std::move(fullName)), help_(std::move(help)),
                 ctx_(std::move(ctx)), bounds_(std::move(bounds)),
                 children_(maxKids) {}

Histogram& labels(std::vector<std::string> vals)
{
   LabelValues key{std::move(vals)};
   key.v.resize(ctx_.schema.size());

   return children_.get(std::move(key), [this](const LabelValues& k)
          {return std::unique_ptr<Histogram>(
                     new Histogram(SeriesLabels(ctx_, name_, k), bounds_));});
}


const std::string& name() const noexcept { return name_; }

void serialize(Serializer& s) const override
{
   s.beginFamily(name_, MetricKind::Histogram, help_);
   for (const auto& h : children_.collect())
       {std::vector<std::uint64_t> cum = h->cumulative();
        s.histogram(name_, h->labels(),
                    HistogramData{h->bounds(), cum, h->value_sum()});
       }
   s.endFamily();
}

void relabel() override { children_.relabel(name_); }

std::size_t removeSeries(const std::vector<ConstLabel>& match) override
{
   auto pred = detail::matchLabels(ctx_.schema, match);
   return pred ? children_.removeIf(pred) : 0;
}

std::size_t sweepSeries() override { return children_.sweep(); }

private:

std::string         name_;
std::string         help_;
LabelContext        ctx_;
std::vector<double> bounds_;
SeriesCache<Histogram> children_;
};

/******************************************************************************/
/*                        S u m m a r y F a m i l y                          */
/******************************************************************************/

//! A family of summaries (count + sum, no quantiles) keyed by variable label
//! values. Identical two-tier child cache to LabeledFamily; children serialize
//! as _sum/_count through Serializer::summary.

class SummaryFamily : public IFamily
{
public:
SummaryFamily(std::string fullName, LabelContext ctx, std::string help,
              std::size_t maxKids = 0)
             : name_(std::move(fullName)), help_(std::move(help)),
               ctx_(std::move(ctx)), children_(maxKids) {}

Summary& labels(std::vector<std::string> vals)
{
   LabelValues key{std::move(vals)};
   key.v.resize(ctx_.schema.size());

   return children_.get(std::move(key), [this](const LabelValues& k)
          {return std::make_unique<Summary>(SeriesLabels(ctx_, name_, k));});
}


const std::string& name() const noexcept { return name_; }

void serialize(Serializer& s) const override
{
   s.beginFamily(name_, MetricKind::Summary, help_);
   for (const auto& m : children_.collect())
       s.summary(name_, m->labels(),
                 SummaryData{m->value_sum(), m->count()});
   s.endFamily();
}

void relabel() override { children_.relabel(name_); }

std::size_t removeSeries(const std::vector<ConstLabel>& match) override
{
   auto pred = detail::matchLabels(ctx_.schema, match);
   return pred ? children_.removeIf(pred) : 0;
}

std::size_t sweepSeries() override { return children_.sweep(); }

private:

std::string  name_;
std::string  help_;
LabelContext ctx_;
SeriesCache<Summary> children_;
};
}
#endif
