#ifndef __XRDMONCOMPAT_HH__
#define __XRDMONCOMPAT_HH__
/******************************************************************************/
/*                                                                            */
/*                       X r d M o n C o m p a t . h h                        */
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

#include <string>

#include "XrdOuc/XrdOucJson.hh"

//-----------------------------------------------------------------------------
//! Record formats of other monitoring tools, made from the documents of
//! xrdmoncollect.
//!
//! The documents of the decoder (XrdMonDecode) follow the OpenTelemetry
//! semantic conventions, and they are the main output. Some consumers read the
//! records of other tools: the per-file records of the OSG collector
//! (xrootd-monitoring-collector), their WLCG form, and the "transfer complete"
//! message of FTS. Each function here makes one such record from one document.
//!
//! The functions have no state: a record is a function of its document. A
//! function returns false, and leaves the record as it is, when the document
//! is not of the kind which the format has (for example, a session document
//! has no OSG record).
//-----------------------------------------------------------------------------

//! The record formats which a destination can ask for.
enum class XrdMonFormat
{
   Otel,     //!< the document itself (the default)
   Osg,      //!< per-file record of the OSG collector, in the form of its Go version
   Wlcg,     //!< WLCG form of the per-file record
   FtsTpc    //!< third-party copy with the field names of the FTS messages
};

//! Number of formats, for a table with one place for each.
constexpr int kXrdMonFormats = 4;

//! Values of the "metadata" object of a WLCG record, which name the producer
//! for the consumer. The defaults are the ones of the OSG collector.
struct XrdMonWlcgOptions
{
   std::string producer = "cms";      //!< metadata.producer
   std::string type     = "aaa-ng";   //!< metadata.type
   std::string host;                  //!< metadata.host: the host of the collector
};

//! Find a format by its name in the configuration: "otel", "osg", "wlcg" or
//! "fts-tpc".
//! @return false for another name, with the format unchanged.
bool XrdMonFormatOf(const std::string& name, XrdMonFormat& format);

//! The name of a format in the configuration.
const char* XrdMonFormatName(XrdMonFormat format);

//! The per-file-close record of the OSG collector, from a document of a file
//! close (event xrootd.read or xrootd.write). The field names, types, units
//! and defaults are the ones of the Go collector (CollectorRecord in
//! collector/correlator.go of xrootd-monitoring-shoveler): times in seconds,
//! all the fields present. The README lists the differences which remain.
bool XrdMonOsgFileRecord(const nlohmann::json& doc, nlohmann::json& rec);

//! The WLCG form of the per-file record (WLCGRecord in
//! collector/wlcg_converter.go), from a document of a file close. The
//! unique_id comes from the trace and span ids of the document, so the same
//! document always gives the same id.
bool XrdMonWlcgFileRecord(const nlohmann::json& doc,
                          const XrdMonWlcgOptions& opts, nlohmann::json& rec);

//! A third-party copy with the field names of the FTS "transfer complete"
//! message, from a g-stream document of the provider "tpc". It has only the
//! fields which the storage server knows. A field which only FTS knows (the
//! job and file ids, the VO, the activity, the checksum times) is absent.
bool XrdMonFtsTpcRecord(const nlohmann::json& doc, nlohmann::json& rec);

//! Make the record of a format from a document.
//! @return false if the format has no record for this document, or if the
//!         format is Otel (the document itself is the record).
bool XrdMonConvert(XrdMonFormat format, const nlohmann::json& doc,
                   const XrdMonWlcgOptions& opts, nlohmann::json& rec);

//! The time of a "Beg" or "End" field of a TPC record of the server, in Unix
//! seconds with a fraction, or 0 if the text is not a time. The server writes
//! UTC as "YYYY-MM-DDTHH:MM:SS.<fraction>Z" (XrdXrootdTpcMon::getUTC).
//!
//! The fraction is in microseconds. A server before 6.3 printed it without
//! leading zeros, so 96952 microseconds is ".96952" and 5911 is ".5911"; a
//! fixed server always prints 6 digits. Thus a fraction with fewer than 6
//! digits is a count of microseconds, and reading it as a decimal fraction
//! would be wrong for one time in ten of an old server.
double XrdMonTpcTime(const std::string& text);

#endif
