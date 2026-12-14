#include "pch.h"
#include "SidAllocation.h"

#include <chrono>
#include <sstream>
#include <stdexcept>
#include <variant>
#include <vector>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string.hpp>

namespace chrono = std::chrono;

SidAllocation::SidAllocation()
{
	entries = std::make_unique<std::vector<SidEntry>>();
}

size_t SidAllocation::parse_string(const std::string& input) const
{
	std::istringstream iss(input);
	entries->clear();
	sids_by_airport.clear();
	fixes_by_airport.clear();

	// We _have_ to parse this in order, this is important for the rules engine
	for (std::string line; std::getline(iss, line);)
	{
		// one malformed line (comment, header, typo) only skips that line, not the whole file
		try
		{
			if (auto maybe_entry = parse_line(line); maybe_entry.has_value())
				entries->push_back(maybe_entry.value());
		}
		catch (const std::exception&)
		{
		}
	}

	for (const auto& entry : *entries)
	{
		sids_by_airport[entry.adep].insert(entry.sid);
		fixes_by_airport[entry.adep].insert(entry.exit_point);
	}

	return entries->size();
}

std::optional<SidEntry> SidAllocation::find(const std::string& adep, const std::string& exit_point,
                                            const std::string& ades, const int engine_count,
                                            const std::string& runway,
                                            const chrono::time_point<chrono::system_clock>& now,
                                            const std::vector<std::string>& active_areas, const std::vector<std::string>& active_runways) const
{
	const auto check_runways = [&active_runways](const SidEntry &entry) {
		for (const auto &disallowed : entry.disallowed_runways)
		{
			for (const auto &active : active_runways)
			{
				if (active == disallowed)
				{
					return false;
				}
			}
		}
		return true;
	};

	for (const auto& entry : *entries) // no copy of every entry (strings, vector) per call
	{
		if (entry.adep != adep)
			continue;
		if (entry.exit_point != exit_point)
			continue;
		if (entry.rwy != runway)
			continue;
		if (!does_ades_match(entry.ades, ades)) // empty reference matches any ADES
			continue;
		if (engine_count != 4 && entry.aircraft_class == four_engined)
			continue;
		if (engine_count == 4 && entry.aircraft_class == non_four_engined)
			continue;
		if (!check_runways(entry))
			continue;
		if (!does_activation_match(entry.time_activation, now))
			continue;
		if (!entry.tsa.empty())
		{
			bool tsa_match = false;
			for (auto& area: active_areas)
			{
				if (entry.tsa.find(area) != std::string::npos)
				{
					tsa_match = true;
					break;
				}
			}

			if (tsa_match)
				continue;
		}

		return entry;
	}

	return {};
}

const std::set<std::string>& SidAllocation::sids_for_airport(const std::string& adep) const
{
	static const std::set<std::string> none;
	const auto it = sids_by_airport.find(adep);
	return it == sids_by_airport.end() ? none : it->second;
}

const std::set<std::string>& SidAllocation::fixes_for_airport(const std::string& airport) const
{
	static const std::set<std::string> none;
	const auto it = fixes_by_airport.find(airport);
	return it == fixes_by_airport.end() ? none : it->second;
}

std::optional<SidEntry> SidAllocation::parse_line(const std::string& line)
{
	if (boost::algorithm::starts_with(line, "--"))
		return {}; // Ignore comments

	/*
	 * The file format contains 12 columns, separated by pipe characters.
	 * The columns are:
	 * P1, P2, C, From time(timezone), To time(timezone), SID, ADEP, RWY, CFL, ADES, TSA, disallowed runways, comment
	 * these map to the SidEntry fields of:
	 * exit_point, none, aircraft_class, from_time, to_time, sid, adep, rwy, none, ades, tsa, disallowed_runways, none
	 * the `none` entries are unused columns.
	 */

	std::vector<std::string> columns;
	boost::split(columns, line, boost::is_any_of("|"));

	if (columns.size() != 13)
		return {};

	std::vector<std::string> disallowed_runways;
	boost::split(disallowed_runways, boost::trim_copy(columns[11]), [](char x) {return x == ' '; });

	SidEntry entry = {
		boost::trim_copy(columns[5]),
		boost::trim_copy(columns[0]),
		static_cast<aircraft_class>(std::stoi(columns[2])),
		parse_time_activation(boost::trim_copy(columns[3]),
		                      boost::trim_copy(columns[4])),
		boost::trim_copy(columns[6]),
		boost::trim_copy(columns[9]),
		boost::trim_copy(columns[7]),
		boost::trim_copy(columns[10]),
		disallowed_runways,
	};

	return entry;
}

std::optional<TimeActivation> SidAllocation::parse_time_activation(const std::string& line_start,
                                                                   const std::string& line_end)
{
	const auto parsed_start = parse_activation_time_line(line_start);
	const auto parsed_end = parse_activation_time_line(line_end);

	if (!parsed_start.has_value() || !parsed_end.has_value())
		return {};

	const bool has_weekdays = std::get<0>(parsed_start.value()) && std::get<0>(parsed_end.value());
	return TimeActivation{
		has_weekdays,
		std::get<1>(parsed_start.value()),
		std::get<1>(parsed_end.value()),
		std::get<2>(parsed_start.value()),
	};
}

/**
 * \brief Extracts a singular activation time entry
 * \param line An entry
 * \return bool indicating presence of weekday, tm for other data, char for timezone
 */
std::optional<std::tuple<bool, tm, char>> SidAllocation::parse_activation_time_line(std::string line)
{
	char zone = 'Z';
	// Just a time is 4 characters, zone has 5. If 4, assume zone to be Z
	if (line.size() < 4)
		return {};
	if (!isdigit(line[line.size() - 1]))
	{
		zone = line[line.size() - 1];
		line = line.substr(0, line.size() - 1);
	}

	int hours = 0;
	int minutes = 0;
	int wday = 0;
	bool has_wday = false;
	std::string time = line;

	const auto space_pos = line.find(' ');
	// If a space is found, there _has_ to be content after it, due to trimmed
	if (space_pos != std::string::npos)
	{
		const std::string day_str = line.substr(0, space_pos);
		time = line.substr(space_pos + 1);

		has_wday = true;
		// Weird C wday indexing...
		if (day_str == "SUNDAY")
			wday = 0;
		else if (day_str == "MONDAY")
			wday = 1;
		else if (day_str == "TUESDAY")
			wday = 2;
		else if (day_str == "WEDNESDAY")
			wday = 3;
		else if (day_str == "THURSDAY")
			wday = 4;
		else if (day_str == "FRIDAY")
			wday = 5;
		else if (day_str == "SATURDAY")
			wday = 6;
		else
			has_wday = false;
	}

	const int numeric_time = std::stoi(time);
	hours = numeric_time / 100;
	minutes = numeric_time % 100;

	tm tm{};
	tm.tm_hour = hours;
	tm.tm_min = minutes;
	tm.tm_wday = wday;

	return std::tuple{
		has_wday,
		tm,
		zone,
	};
}

bool SidAllocation::does_ades_match(const std::string& reference, const std::string& in) const
{
	if (reference.empty())
		return true;

	if (reference.at(0) == '=')
		return reference.substr(1, 4) == in;

	if (reference.at(0) == '*')
		return reference.substr(1, 4) != in;

	return false;
}

bool SidAllocation::does_activation_match(const std::optional<TimeActivation>& reference, const chrono::time_point<chrono::system_clock>& now)
{
	if (!reference.has_value())
		return true; // Always active

	auto dest_zone = chrono::locate_zone("UTC");
	if (reference.value().timezone == 'L')
	{
		dest_zone = chrono::locate_zone("Europe/Brussels");
	}

	const auto zoned_now = chrono::zoned_time{ dest_zone, now };
	const auto ymw = chrono::year_month_weekday{ chrono::floor<chrono::days>(zoned_now.get_local_time()) };
	const auto time = chrono::hh_mm_ss(zoned_now.get_local_time() - chrono::floor<chrono::days>(zoned_now.get_local_time()));
	const auto hours = time.hours().count();
	const auto minutes = time.minutes().count();

	const auto start = reference.value().tm_start;
	const auto end = reference.value().tm_end;

	const bool past_start_time = hours > start.tm_hour
		|| (hours == start.tm_hour && minutes >= start.tm_min);
	const bool before_end_time = hours < end.tm_hour
		|| (hours == end.tm_hour && minutes <= end.tm_min);


	if (reference.value().has_weekdays && start.tm_wday != end.tm_wday)
	{
		if (ymw.weekday().c_encoding() == start.tm_wday)
			return past_start_time;

		if (ymw.weekday().c_encoding() == end.tm_wday)
			return before_end_time;

		if (start.tm_wday < end.tm_wday)
		{
			return ymw.weekday().c_encoding() > start.tm_wday && ymw.weekday().c_encoding() < end.tm_wday;
		}

		return ymw.weekday().c_encoding() > start.tm_wday || ymw.weekday().c_encoding() < end.tm_wday;
	}

	// They start and end on the same day and today is not that day.
	if (reference.value().has_weekdays && ymw.weekday().c_encoding() != start.tm_wday)
		return false;

	// Do the time
	// Simplified, I should in theory also compare the minutes.
	if (start.tm_hour > end.tm_hour)
		return past_start_time || before_end_time;

	return past_start_time && before_end_time;
}
