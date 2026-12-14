#pragma once
#include <functional>
#include <map>
#include <set>
#include <string>
#include <chrono>
#include <optional>

#include "EuroScopePlugIn.h"
#include "SidAllocation.h"
#include "LaraParser.h"

constexpr int PREACTIVE_MINUTES = 20;

class ProcedureAssigner
{
private:
	const std::map<std::string, std::vector<std::string>>* departure_runways;
	const std::map<std::string, std::vector<std::string>>* arrival_runways;
	std::set<std::string> airports;
	struct CacheEntry
	{
		std::optional<SidEntry> entry;
		std::chrono::steady_clock::time_point created;
	};
	std::map<std::string, CacheEntry> cache; // callsign -> suggestion, expires after a few minutes
	std::function<void(const std::string&)> debug_printer;
	/**
 * \brief Verifies if we should still process the flight plan. This checks, but does not modify the `processed` var,
 * ensure the caller inserts the callsign into this set.
 * \param flight_plan A flight plan to check
 * \param ignore_already_assigned Ignore the fact that this plan may already have a SID
 * \return true if the flight plan should be processed
 */
	bool should_process(const EuroScopePlugIn::CFlightPlan& flight_plan, bool ignore_already_assigned = false) const;
	SidAllocation sid_allocation;
	LaraParser lara_parser;
	std::optional<std::string> get_runway(const EuroScopePlugIn::CFlightPlan& flight_plan, const std::string& sid_fix) const;

public:
	ProcedureAssigner(std::function<void(const std::string&)> printer);
	/**
	 * \brief Processes a flight plan, potentially assigning a new RWY and SID.
	 * This method is idempotent and can be called as often as desired on the same flight plan.
	 * Changes by controllers will not be overwritten.
	 * \param flight_plan Flight plan to process
	 * \param force Determines if we will assign for those with an existing SID
	 * \return A SidEntry if successful, otherwise none
	 */
	std::optional<SidEntry> process_flight_plan(const EuroScopePlugIn::CFlightPlan& flight_plan, bool force = false);
	/**
	 * \brief Downloads the SID allocation file. Touches no EuroScope or member state, safe to run on a worker thread.
	 * \return The file content. Throws on failure.
	 */
	static std::string download_sid_allocation();
	/**
	 * \brief Parses a downloaded SID allocation file (main thread only) and clears the suggestion cache.
	 * \return Amount of allocation rules parsed.
	 */
	size_t parse_sid_allocation(const std::string& allocation);
	/**
	 * \brief Reads LARA instructions relative to dll path from TopSky
	 * \return Amount of parsed LARA entries
	 */
	size_t setup_lara(bool always = false) const;
	/**
	 * \brief Marks all flight plans for processing on next update, regardless of previous state.
	 */
	void reprocess_all();
	/**
	 * \brief Handles a pilot disconnecting and freeing a callsign
	 * \param flight_plan The disconnected flight plan
	 */
	void on_disconnect(const EuroScopePlugIn::CFlightPlan& flight_plan);
	/**
	 * \brief Forgets the cached suggestion of a callsign, e.g. when its flight plan (route, destination) changed.
	 */
	void invalidate(const std::string& callsign);
	void set_runways(const std::map<std::string, std::vector<std::string>>* active_departure_runways, const std::map<std::string, std::vector<std::string>>* active_arrival_runways);
	/**
	 * \brief Suggests, but does not assign, a procedure for the provided flight plan, using caching.
	 * \param flight_plan Flight plan to suggest a procedure for
	 * \param ignore_already_assigned Suggest for flight plans with a SID already assigned
	 * \return Perhaps a suggestion
	 */
	std::optional<SidEntry> suggest(const EuroScopePlugIn::CFlightPlan& flight_plan, bool ignore_already_assigned = false);
	size_t area_rules_count() const;
};
