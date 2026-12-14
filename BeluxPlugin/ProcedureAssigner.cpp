#include "pch.h"
#include "ProcedureAssigner.h"
#include "BeluxUtil.hpp"

#include <algorithm>
#include <boost/algorithm/string.hpp>
#include <utility>
#include <variant>
#include <cctype>
#include <string_view>

extern bool DEBUG_print; // BeluxPlugin.cpp

// Builds the message only when debug mode is on: the texts (with routes) are made for every aircraft every few seconds
#define DEBUG_LOG(text) do { if (DEBUG_print) debug_printer(text); } while (false)

namespace
{
	enum class FixMatch { None, Sid, Exact };

	/**
	 * Does a route element stand for the fix? Whole names only, a trailing "/..." (speed/level, runway) is ignored:
	 * "CIV" and "CIV/N0450F350" are Exact, SID names like "CIV5C" or "CIV5C/25R" are Sid,
	 * "CIVIL" or "DECIV" are None (a plain substring search matched those too).
	 */
	FixMatch match_fix(std::string_view element, std::string_view fix)
	{
		if (fix.empty()) return FixMatch::None;

		const size_t slash = element.find('/');
		const std::string_view core = (slash == std::string_view::npos) ? element : element.substr(0, slash);

		if (core == fix) return FixMatch::Exact;
		if (core.size() > fix.size() && core.starts_with(fix) &&
			std::isdigit(static_cast<unsigned char>(core[fix.size()])))
			return FixMatch::Sid;
		return FixMatch::None;
	}

	struct RouteElement
	{
		std::string_view text;
		size_t end; // position just after the element in the route string
	};

	/** Splits a route on whitespace, keeping where each element ends. The views point into route. */
	std::vector<RouteElement> split_route(const std::string& route)
	{
		std::vector<RouteElement> out;
		size_t pos = 0;
		while (pos < route.size())
		{
			while (pos < route.size() && std::isspace(static_cast<unsigned char>(route[pos]))) ++pos;
			const size_t begin = pos;
			while (pos < route.size() && !std::isspace(static_cast<unsigned char>(route[pos]))) ++pos;
			if (pos > begin) out.push_back({ std::string_view(route).substr(begin, pos - begin), pos });
		}
		return out;
	}

	std::vector<RouteElement> split_route(std::string&&) = delete; // the views would point into a destroyed temporary

	/** How long a suggestion stays cached: time based SID rules and LARA areas change over time. */
	constexpr auto CACHE_LIFETIME = std::chrono::minutes(2);
}

bool ProcedureAssigner::should_process(const EuroScopePlugIn::CFlightPlan& flight_plan,
	bool ignore_already_assigned) const
{
	if (flight_plan.GetClearenceFlag())
		return false; // No reason to change it from under the ATCO

	const auto adep = std::string(flight_plan.GetFlightPlanData().GetOrigin());
	if (!airports.contains(adep))
		return false; // Not an airport we handle

	if (!flight_plan.IsValid() || !flight_plan.GetCorrelatedRadarTarget().IsValid())
		return false; // Invalid flight plan

	if (strcmp(flight_plan.GetTrackingControllerId(), "") != 0 && !flight_plan.GetTrackingControllerIsMe())
		return false; // Is tracked and not tracked by me

	if (flight_plan.GetCorrelatedRadarTarget().GetPosition().GetPressureAltitude() > 1500)
		return false; // Flying: Altitude > 1500 feet

	if (flight_plan.GetCorrelatedRadarTarget().GetPosition().GetPressureAltitude() == 0)
		return false; // Altitude == 0 -> uncorrelated? altitude should never be zero

	const std::string callsign = flight_plan.GetCallsign();
	if (!ignore_already_assigned)
	{
		const std::string route = flight_plan.GetFlightPlanData().GetRoute();
		DEBUG_LOG("Checking if we have a SID for " + callsign + " in " + route);
		const auto& sids = sid_allocation.sids_for_airport(adep);
		for (auto& sid : sids)
		{
			if (route.find(sid) != std::string::npos)
			{
				DEBUG_LOG("Found a SID for " + callsign);
				return false; // We assume a SID was already assigned by a controller
			}
		}
		DEBUG_LOG("Did not find SID for " + callsign + " at " + adep);
	}

	return true;
}

std::optional<std::string> ProcedureAssigner::get_runway(const EuroScopePlugIn::CFlightPlan& flight_plan,
	const std::string& sid_fix) const
{
	const std::string origin = flight_plan.GetFlightPlanData().GetOrigin();
	if (!departure_runways->contains(origin))
	{
		return {};
	}
	const auto& origin_runways = departure_runways->at(origin);
	if (origin_runways.empty())
		return {};

	// Tiny optimisation, also takes care of our single-runway minors
	if (departure_runways->at(origin).size() == 1)
		return origin_runways.at(0);

	// The runway list keeps the sector file order (not sorted), so search it linearly
	const auto has_runway = [&origin_runways](const char* name)
	{
		return std::ranges::find(origin_runways, std::string(name)) != origin_runways.end();
	};

	if (origin == "EBLG")
	{
		// For EBLG, we never assign 22R/04L by default
		const bool has_04R = has_runway("04R");
		const bool has_22L = has_runway("22L");

		if (has_04R)
			return "04R";

		if (has_22L)
			return "22L";

		return origin_runways.at(0); // IDK what to do here woops
	}

	// Should only get here at EBBR
	const bool has_25R = has_runway("25R");
	const bool has_19 = has_runway("19");
	const bool has_07R = has_runway("07R");
	const char wtc = flight_plan.GetFlightPlanData().GetAircraftWtc();

	if (has_25R && has_19)
	{
		if (wtc == 'H' || wtc == 'J')
		{
			// This is a simplification, but in accordance with the procedures.
			return "25R";
		}

		if (sid_fix == "ELSIK" || sid_fix == "NIK" || sid_fix == "HELEN" || sid_fix == "DENUT" || sid_fix == "KOK" ||
			sid_fix == "CIV")
		{
			return "25R";
		}

		return "19";
	}

	return has_07R ? "07R" : origin_runways.at(0);
}

ProcedureAssigner::ProcedureAssigner(std::function<void(const std::string&)> printer)
{
	departure_runways = new std::map<std::string, std::vector<std::string>>();
	arrival_runways = new std::map<std::string, std::vector<std::string>>();
	debug_printer = std::move(printer);
}

// TODO: a lot of the data in this loop should really be cached between planes in one iteration...
std::optional<SidEntry> ProcedureAssigner::process_flight_plan(const EuroScopePlugIn::CFlightPlan& flight_plan,
	bool force)
{
	const std::string callsign = flight_plan.GetCallsign();

	if (!should_process(flight_plan, force))
	{
		DEBUG_LOG(callsign + ": Unconcerned during process");
		return {};
	}

	auto flight_plan_data = flight_plan.GetFlightPlanData();
	std::string route_string = flight_plan_data.GetRoute();

	// If route contains something like EBBR/25R
	if (!force && route_string.find(std::string(flight_plan_data.GetOrigin()) + "/") != std::string::npos)
	{
		// Assume controller executed a manual runway change and abort.
		return {};
	}

	const auto maybe_sid = suggest(flight_plan, force);

	if (!maybe_sid.has_value())
	{
		DEBUG_LOG(callsign + ": Empty Sid entry during process");
		return {};
	}

	const auto& sid = maybe_sid.value();

	/*
	 * We now need to turn our route into something like CIV5C/25R CIV ...
	 * Whilst keeping in mind our flight plan may be any of the following funsies:
	 * - EBBR/07L CIV MEDIL
	 * - CIV MEDIL
	 * - CIV
	 * - CIV8J
	 * - Or literally anything else
	 *
	 * We only know that somewhere in there, we *should* find 'CIV '.
	 * We will thus simply remove everything up to and including the SID exit fix, and start afresh.
	 * The FIRST element that is the fix itself wins (e.g. "CIV"), otherwise the first SID named after it (e.g. "CIV8J").
	 * Whole elements only: a later fix like "DECIV" or "CIVIL" must not be taken for "CIV".
	 */
	const auto elements = split_route(route_string);
	std::optional<size_t> end;
	for (const FixMatch wanted : { FixMatch::Exact, FixMatch::Sid })
	{
		for (const auto& element : elements)
		{
			if (match_fix(element.text, sid.exit_point) == wanted)
			{
				end = element.end;
				break;
			}
		}
		if (end.has_value()) break;
	}

	if (!end.has_value())
	{
		DEBUG_LOG(callsign + ": No SID exit during processing");
		return {};
	}

	const std::string rest = boost::trim_left_copy(route_string.substr(*end));

	/*
	 * Use CIV5K/25R instead of EBBR/25R CIV5K to work around a euroscope bug
	 * that would otherwise clear everything in the route to just past the first fix,
	 * losing the initial fix irrecoverably and making a mess
	 * whenever a different runway would be manually assigned.
	 *
	 * References:
	 * - https://forum.vatsim.net/t/euroscope-deletes-initial-fix-on-runway-change/6962
	 * - https://gitlab.com/belux-vacc/belux-euroscope-plugin/-/issues/5
	 */
	route_string = sid.sid + "/" + sid.rwy
		+ " " + sid.exit_point
		+ (rest.empty() ? "" : " " + rest);
	flight_plan_data.SetRoute(route_string.c_str());

	return flight_plan_data.AmendFlightPlan() ? sid : std::optional<SidEntry>{};
}

std::string ProcedureAssigner::download_sid_allocation()
{
	return BeluxUtil::http_request("beluxvacc.org", "/files/navigation_department/datafiles/SID_ALLOCATION.txt",
	                               true, "GET", "", "", 5000);
}

size_t ProcedureAssigner::parse_sid_allocation(const std::string& allocation)
{
	const size_t parsed = sid_allocation.parse_string(allocation);
	cache.clear(); // suggestions made without (or with old) allocation rules are stale now
	return parsed;
}

size_t ProcedureAssigner::setup_lara(bool always) const
{
	if (!always && lara_parser.count() > 0)
		return lara_parser.count();

	try
	{
		// Getting the DLL file folder
		char dll_path_file[_MAX_PATH];
		GetModuleFileNameA(reinterpret_cast<HINSTANCE>(&__ImageBase), dll_path_file, sizeof(dll_path_file));
		std::string lara_path = dll_path_file;
		lara_path.resize(lara_path.size() - strlen("Belux\\Belux.dll"));
		lara_path += "\\TopSky\\TopSkyAreasManualAct.txt";
		std::ifstream ifs(lara_path);
		const std::string allocation_file((std::istreambuf_iterator<char>(ifs)),
			(std::istreambuf_iterator<char>()));
		return lara_parser.parse_string(allocation_file);
	}
	catch (exception& e)
	{
		const auto msg = "Could not parse LARA, areas may be inaccurate: " + std::string(e.what());
		DEBUG_LOG(msg);
		return 0;
	}
}

void ProcedureAssigner::reprocess_all()
{
	cache.erase(cache.begin(), cache.end());
}

void ProcedureAssigner::on_disconnect(const EuroScopePlugIn::CFlightPlan& flight_plan)
{
	invalidate(flight_plan.GetCallsign());
}

void ProcedureAssigner::invalidate(const std::string& callsign)
{
	cache.erase(callsign);
}

void ProcedureAssigner::set_runways(
	const std::map<std::string, std::vector<std::string>>* active_departure_runways, const std::map<std::string, std::
	vector<std::string>>*active_arrival_runways)
{
	departure_runways = active_departure_runways;
	arrival_runways = active_arrival_runways;
	airports.erase(airports.begin(), airports.end());


	for (const auto& [fst, snd] : *active_departure_runways)
	{
		airports.insert(fst);
	}

	cache.erase(cache.begin(), cache.end());
}

std::optional<SidEntry> ProcedureAssigner::suggest(const EuroScopePlugIn::CFlightPlan& flight_plan,
	bool ignore_already_assigned)
{
	const std::string callsign = flight_plan.GetCallsign();

	// See if we have it cached (and the entry is recent enough)
	const auto now_steady = std::chrono::steady_clock::now();
	if (const auto cached = cache.find(callsign);
		cached != cache.end() && now_steady - cached->second.created < CACHE_LIFETIME)
	{
		return cached->second.entry;
	}

	const auto remember = [this, &callsign, now_steady](const std::optional<SidEntry>& entry)
	{
		cache.insert_or_assign(callsign, CacheEntry{ entry, now_steady });
	};

	// Did not have it cached, recalculate: first route element that is a SID exit fix (or a SID named after one)
	const auto route_text = std::string(flight_plan.GetFlightPlanData().GetRoute());
	std::string sid_fix;
	const auto& sid_fixes = sid_allocation.fixes_for_airport(flight_plan.GetFlightPlanData().GetOrigin());

	for (const auto& element : split_route(route_text))
	{
		for (const auto& fix : sid_fixes)
		{
			if (match_fix(element.text, fix) != FixMatch::None)
			{
				sid_fix = fix;
				break;
			}
		}
		if (!sid_fix.empty()) break;
	}

	if (sid_fix.empty())
	{
		DEBUG_LOG(callsign + ": No sid fix in suggest");
		remember({});
		return {};
	}

	const auto maybe_runway = get_runway(flight_plan, sid_fix);
	if (!maybe_runway.has_value())
	{
		DEBUG_LOG(callsign + ": No RWY in suggest");
		remember({});
		return {};
	}

	const auto& runway = maybe_runway.value();

	const auto flight_plan_data = flight_plan.GetFlightPlanData();
	time_t raw_time;
	time(&raw_time);
	// Add 20 minutes, in seconds
	raw_time += PREACTIVE_MINUTES * 60;
	// Get a tm struct for now in UTC
	tm now;
	gmtime_s(&now, &raw_time);
	const auto chrono_now = std::chrono::system_clock::now();

	const auto areas = lara_parser.get_active(now);

	const std::string adep = flight_plan_data.GetOrigin();

	// An airport can have active departure runways but no active arrival runway (e.g. departures only),
	// at() would throw here and take EuroScope down from OnGetTagItem.
	static const std::vector<std::string> no_runways;
	const auto arr = arrival_runways->find(adep);
	const auto& active_arrival_runways = (arr != arrival_runways->end()) ? arr->second : no_runways;

	auto entry = sid_allocation.find(adep,
		sid_fix,
		flight_plan_data.GetDestination(),
		flight_plan_data.GetEngineNumber(),
		runway, chrono_now, areas, active_arrival_runways);
	remember(entry);
	return entry;
}

size_t ProcedureAssigner::area_rules_count() const
{
	return lara_parser.count();
}
