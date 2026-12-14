#include "pch.h"
#include <string>
#include "BeluxGatePlanner.hpp"
#include <boost/json.hpp>
#include <utility>

using namespace boost::json;

/*
 * Parses JSON in the following form into a map of {callsign: BeluxGateEntry}
 * [{"airport_ICAO":{"callsign":"gate", "callsign":"gate"}}]
 */
void BeluxGatePlanner::parse_json(std::string const& data) {
    /* received no data or error (the full HTTP body may end with a newline) */
    const size_t last = data.find_last_not_of(" \t\r\n");
    if (last == std::string::npos || data[last] != ']' || data.compare(0, last + 1, "[]") == 0) {
        return;
    }

    std::map<std::string, BeluxGateEntry> temp_gate_list;

	// I use the throwing version of all this, then just set the gate list empty if something goes wrong..
	try {
		const auto parsed = parse(data);
		const auto& document = parsed.as_array().at(0).as_object(); // reference: no copy of the whole object
		for (const auto& airport_entry : document)
		{
			const auto airport = std::string(airport_entry.key());
			const auto& entries = airport_entry.value().as_object();
			for (const auto& entry : entries)
			{
				const std::string callsign = entry.key();
				const std::string gate = std::string(entry.value().as_string());
				BeluxGateEntry gate_entry(callsign, airport, gate);
				if (this->gate_list.contains(callsign))
				{
					gate_entry.gate_has_changed = this->gate_list.at(callsign).gate != gate;
				}
				temp_gate_list.insert_or_assign(callsign, std::move(gate_entry));
			}
		}
	} catch (std::exception const&)
	{
		// Malformed answer: keep the gates we already have instead of replacing them with a half-filled list
		return;
	}

    this->gate_list = std::move(temp_gate_list);
}