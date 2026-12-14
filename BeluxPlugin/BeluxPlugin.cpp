#include "pch.h"
#include "BeluxPlugin.hpp"

#include <numeric>
#include <string>
#include <map>
#include <set>
#include <utility>
#include <iomanip>
#include <Windows.h>
#include <cstdio>
#include <optional>
#include <algorithm>
#include <cstring>
#include <Psapi.h>

#pragma comment(lib, "Psapi.lib")

using namespace std;
using namespace EuroScopePlugIn;

namespace
{
	constexpr const char* REQ_TAG = ".BELUX_REQ_";
	constexpr const char* AUTO_TAG = ".BELUX_AUTO_";
	constexpr const char* INT_TAG = ".BELUX_INT_";

	struct RequestKind
	{
		const char* label; // popup list entry
		const char* type; // internal name / sync name
		char letter; // tag item prefix
	};

	constexpr RequestKind REQUEST_KINDS[] = {
		{ "Clearance", "clearance", 'C' },
		{ "Startup", "startup", 'S' },
		{ "Pushback", "pushback", 'P' },
		{ "Taxi", "taxi", 'T' },
		{ "Departure", "departure", 'D' },
	};

	const RequestKind* requestKindByLabel(const string& label)
	{
		for (const auto& kind : REQUEST_KINDS) if (label == kind.label) return &kind;
		return nullptr;
	}

	const RequestKind* requestKindByType(const string& type)
	{
		for (const auto& kind : REQUEST_KINDS) if (boost::iequals(type, kind.type)) return &kind;
		return nullptr;
	}

	/**
	 * Stations that cover other airports than the one in their callsign (callsign pattern with * wildcard -> airports).
	 * They count as controllers of all listed airports for the lowest-station check. Add stations here.
	 */
	const map<string, vector<string>> COVERAGE = {
		{ "EBBR_*APP", { "EBBR", "EBMB", "EBAW", "EBCI" } },
		{ "EBBR_*DEP", { "EBBR", "EBMB", "EBAW", "EBCI" } }, // departure position, same level as approach
		{ "EBBR_*", { "EBBR", "EBMB" } },
	};

	/** Case insensitive match of text against a pattern where * stands for any characters. */
	bool globMatch(const string& pattern, const string& text)
	{
		const auto same = [](char a, char b) { return std::toupper(static_cast<unsigned char>(a)) == std::toupper(static_cast<unsigned char>(b)); };

		size_t p = 0, t = 0, star = string::npos, mark = 0;
		while (t < text.size())
		{
			if (p < pattern.size() && pattern[p] == '*') { star = p++; mark = t; }
			else if (p < pattern.size() && same(pattern[p], text[t])) { ++p; ++t; }
			else if (star != string::npos) { p = star + 1; t = ++mark; }
			else return false;
		}
		while (p < pattern.size() && pattern[p] == '*') ++p;
		return p == pattern.size();
	}

	struct StatusName
	{
		const char* name;
		BeluxGroundStatus status;
	};

	// accepted spellings: ES ground states (NSTS, STUP, ...) and GroundRadar scratch pad strings (ST-UP, DE-ICE, ...)
	constexpr StatusName STATUS_NAMES[] = {
		{ "NOSTATE", BeluxGroundStatus::NoState }, { "NSTS", BeluxGroundStatus::NoState },
		{ "ONFREQ", BeluxGroundStatus::OnFreq },
		{ "DE-ICE", BeluxGroundStatus::Stby },
		{ "ST-UP", BeluxGroundStatus::Stup }, { "STUP", BeluxGroundStatus::Stup },
		{ "PUSH", BeluxGroundStatus::Push },
		{ "TAXI", BeluxGroundStatus::Taxi },
		{ "LINEUP", BeluxGroundStatus::Lineup },
		{ "DEPA", BeluxGroundStatus::Takeoff },
		{ "TXIN", BeluxGroundStatus::TaxiIn },
		{ "PARK", BeluxGroundStatus::Parked },
	};

	std::optional<BeluxGroundStatus> statusFromString(const string& value)
	{
		for (const auto& entry : STATUS_NAMES) if (value == entry.name) return entry.status;
		return std::nullopt;
	}

	/** The string written to the scratch pad so that ES / GroundRadar of the other controllers pick the status up. */
	const char* statusToScratch(BeluxGroundStatus status)
	{
		switch (status)
		{
		case BeluxGroundStatus::NoState: return "NOSTATE";
		case BeluxGroundStatus::OnFreq: return "ONFREQ";
		case BeluxGroundStatus::Stby: return "DE-ICE";
		case BeluxGroundStatus::Stup: return "ST-UP";
		case BeluxGroundStatus::Push: return "PUSH";
		case BeluxGroundStatus::Taxi: return "TAXI";
		case BeluxGroundStatus::Lineup: return "LINEUP";
		case BeluxGroundStatus::Takeoff: return "DEPA";
		case BeluxGroundStatus::TaxiIn: return "TXIN";
		case BeluxGroundStatus::Parked: return "PARK";
		}
		return "NOSTATE";
	}

	/** Percent-encodes everything except unreserved characters (RFC 3986), for form bodies. */
	string urlEncode(const string& value)
	{
		static const char* hex = "0123456789ABCDEF";
		string out;
		for (const unsigned char ch : value)
		{
			if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~')
			{
				out += static_cast<char>(ch);
			}
			else
			{
				out += '%';
				out += hex[ch >> 4];
				out += hex[ch & 0x0F];
			}
		}
		return out;
	}

	string upperCopy(string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
		return s;
	}

	/** Returns the value following tag in the (upper case) scratch pad, up to the next space. */
	std::optional<string> tagValue(const string& scratch, const char* tag)
	{
		const size_t pos = scratch.find(tag);
		if (pos == string::npos) return std::nullopt;

		string value = scratch.substr(pos + strlen(tag));
		const size_t space = value.find(' ');
		if (space != string::npos) value.erase(space);
		return boost::trim_copy(value);
	}
}


#ifdef _DEBUG
bool DEBUG_print = true;
#else
bool DEBUG_print = false;
#endif

// Time (in seconds) before we request new information about this flight from the API.
constexpr int DATA_RETENTION_LENGTH = 60;

BeluxPlugin::BeluxPlugin(void) : CPlugIn(EuroScopePlugIn::COMPATIBILITY_CODE, MY_PLUGIN_NAME, MY_PLUGIN_VERSION,
                                         MY_PLUGIN_DEVELOPER, MY_PLUGIN_COPYRIGHT)
{
	loadJSONconfig();
	versionCheck(); // answer arrives later (OnTimer), the first gate fetch is started from there

	procedureAssigner = new ProcedureAssigner([this](const std::string& text)
	{
		printDebugMessage("SID", text);
	});

	getActiveRunways();
	procedureAssigner->set_runways(&activeDepRunways, &activeArrRunways);
	if (procedureAssigner->setup_lara() < 1)
	{
		printMessage("SID", "Could not parse LARA");
		laraWarned = true; // the retries in OnTimer stay quiet
	} else
	{
		DisplayUserMessage("Belux Plugin", "SID", "Areas loaded", true, true, false, false, false);
	}

	// Register Tag item(s).
	RegisterTagItemType("Assigned Gate", TagDefinitions::item_gate_assign);
	RegisterTagItemFunction("refresh assigned gate", TagDefinitions::function_gate_refresh);
	RegisterTagItemType("Mach number", TagDefinitions::item_mach_number);
	RegisterTagItemFunction("Auto SID + squawk", TagDefinitions::function_auto_assign);
	RegisterTagItemType("Procedure Suggestion", TagDefinitions::item_proc_suggestion);
	RegisterTagItemType("VSpeed", TagDefinitions::vspeed);
	RegisterTagItemType("Intersection (able)", TagDefinitions::item_intersection_able);
	RegisterTagItemType("Intersection (cleared)", TagDefinitions::item_intersection_cleared);
	RegisterTagItemFunction("Set runway intersection", TagDefinitions::function_intersection_set);
	RegisterTagItemFunction("Select runway intersection as able", TagDefinitions::function_intersection_able);
	RegisterTagItemType("Request", TagDefinitions::item_request);
	RegisterTagItemType("Request Timer", TagDefinitions::item_request_timer);
	RegisterTagItemFunction("Request Menu", TagDefinitions::function_request_menu);

	requestMetar("EBLG");

	if (function_mach_visualisation)
	{
		requestWeatherFile();
	}

	runInBackground(&ProcedureAssigner::download_sid_allocation, [this](const string& body, const string& error)
	{
		size_t parsed = 0;
		try
		{
			parsed = procedureAssigner->parse_sid_allocation(body);
			printDebugMessage("SID", "Parsed SID allocations: " + std::to_string(parsed));
		}
		catch (const exception&)
		{
			printDebugMessage("SID", "Caught an exception");
		}
		if (parsed < 1)
		{
			printMessage("SID", "Could not parse SID allocation file.");
		}
	});

	detectExternalPlugins();
	refreshControllers();

}

BeluxPlugin::~BeluxPlugin()
{
	// waits for running downloads (all have timeouts), their results are dropped
	backgroundTasks.clear();

	for (auto* screen : screens) screen->detach();
	screens.clear();
	delete procedureAssigner;
}

void BeluxPlugin::versionCheck()
{
	string loadingMessage = MY_PLUGIN_VERSION;
	loadingMessage += " loaded.";
	DisplayUserMessage("Message", "Belux Plugin", loadingMessage.c_str(), true, true, true, false, false);
	DisplayUserMessage("Belux Plugin", "Plugin version", loadingMessage.c_str(), true, true, true, false, false);

	if (std::string(MY_PLUGIN_VERSION).find('-') != std::string::npos)
	{
		versionState = VersionState::Unknown;
		DisplayUserMessage("Belux Plugin", "Plugin version", "using BETA version --> skiped verifying version", true,
		                   true, true, false, false);
		FetchAndProcessGates();
		return;
	}

	const int timeout = timeout_value;
	runInBackground([timeout] { return GetLatestPluginVersion(timeout); },
	                [this](const string& body, const string& error)
	{
		const string latest_version = boost::trim_copy_if(body, boost::is_any_of(" \t\r\n\""));

		if (!error.empty() || latest_version.empty())
		{
			// couldn't check: keep everything enabled, as before
			versionState = VersionState::Unknown;
			if (!error.empty()) showHttpsError(error);
			DisplayUserMessage("Belux Plugin", "Plugin version", "Failed verifying latest version", true, true, true,
			                   false, false);
		}
		else if (latest_version != MY_PLUGIN_VERSION)
		{
			// blocks the gate API for this session, no matter what the config or .belux gateon say
			versionState = VersionState::Outdated;
			const string message = "You are using an older version of the Belux plugin. Updating to " + latest_version +
				" is adviced. For safety, API-based functions have been disabled";
			DisplayUserMessage("Belux Plugin", "Plugin version", message.c_str(), true, true, true, true, true);
		}
		else
		{
			versionState = VersionState::Latest;
			DisplayUserMessage("Belux Plugin", "Plugin version", "You are using the latest version", true, true,
			                   true, false, false);
		}

		FetchAndProcessGates(); // first gate fetch, does nothing when outdated or switched off
	});
}

void BeluxPlugin::loadJSONconfig()
{
	// Getting the DLL file folder
	char DllPathFile[_MAX_PATH];
	string DllPath;

	GetModuleFileNameA(HINSTANCE(&__ImageBase), DllPathFile, sizeof(DllPathFile));
	DllPath = DllPathFile;
	DllPath.resize(DllPath.size() - strlen("belux.dll"));
	string configPath = DllPath + "\\belux_config.json";

	stringstream ss;
	ifstream ifs(configPath.c_str(), std::ios::binary);
	if (ifs.is_open())
	{
		ss << ifs.rdbuf();
		ifs.close();
		printDebugMessage("config", "Loading belux JSON config... ");
		Document document;
		if (document.Parse<0>(ss.str().c_str()).HasParseError() || !document.IsObject())
		{
			AfxMessageBox(
				"An error parsing Belux configuration occurred.\nOnce fixed, reload the config by typing '.belux reload'",
				MB_OK);
			return; // reading members of a broken document asserts / is undefined behaviour
		}

		// member lookup that never asserts: nullptr if missing
		const auto member = [](const rapidjson::Value& obj, const char* key) -> const rapidjson::Value*
		{
			if (!obj.IsObject()) return nullptr;
			const auto it = obj.FindMember(key);
			return it == obj.MemberEnd() ? nullptr : &it->value;
		};
		const auto wrongType = [this](const string& key, const char* expected)
		{
			printMessage("Config", "'" + key + "' should be " + expected + ", setting ignored.");
		};

		if (const auto* v = member(document, "debug_mode"))
		{
			if (v->IsBool())
			{
				DEBUG_print = v->GetBool();
				printDebugMessage("config", "debug mode " + string(DEBUG_print ? "enabled" : "disabled"));
			}
			else wrongType("debug_mode", "true or false");
		}
		if (const auto* v = member(document, "API_timeout"))
		{
			if (v->IsInt() && v->GetInt() > 0)
			{
				timeout_value = v->GetInt();
				printDebugMessage("config", "API timeout to " + std::to_string(timeout_value));
			}
			else wrongType("API_timeout", "a positive whole number");
		}
		if (const auto* v = member(document, "on_gate_change"))
		{
			const string ogc = v->IsString() ? v->GetString() : string();
			if (ogc == "blink")
			{
				on_gate_change = 2;
				printDebugMessage("config", "Alert on gate change: on");
			}
			else if (ogc == "quiet")
			{
				on_gate_change = 1;
				printDebugMessage("config", "Alert on gate change: quietly");
			}
			else if (ogc == "none")
			{
				on_gate_change = 0;
				printDebugMessage("config", "Alert on gate change: off");
			}
			else
			{
				printDebugMessage("config", "Alert on gate change: invalid (default to on)");
			}
		}
		else { printDebugMessage("config", "No alert on gate change config."); }
		if (const auto* functionalities = member(document, "functionalities"))
		{
			const auto readSwitch = [&](const char* key, bool& out, const char* label)
			{
				const auto* v = member(*functionalities, key);
				if (v == nullptr) return;
				if (!v->IsBool())
				{
					wrongType(string("functionalities.") + key, "true or false");
					return;
				}
				out = v->GetBool();
				printDebugMessage("config", string(label) + (out ? " enabled" : " disabled"));
			};

			if (!functionalities->IsObject()) wrongType("functionalities", "an object");
			readSwitch("fetch_gates", function_fetch_gates, "Gate assigner");
			readSwitch("set_initial_climb", function_set_initial_climb, "Initial climb");
			readSwitch("mach_visualisation", function_mach_visualisation, "Mach visualisation");
		}
		if (const auto* vspeed = member(document, "vspeed"))
		{
			if (const auto* v = member(*vspeed, "threshold"))
			{
				if (v->IsUint()) vspeed_threshold = v->GetUint();
				else wrongType("vspeed.threshold", "a positive whole number");
			}
		}
		if (const auto* cfg = member(document, "requests"); cfg != nullptr && cfg->IsObject())
		{
			// minutes after which the request timer turns yellow / red
			if (const auto* v = member(*cfg, "caution_minutes"); v != nullptr && v->IsInt()) request_caution_minutes = v->GetInt();
			if (const auto* v = member(*cfg, "warning_minutes"); v != nullptr && v->IsInt()) request_warning_minutes = v->GetInt();
		}
		intersectionList.clear();
		if (document.HasMember("intersection") && document["intersection"].IsObject())
		{
			const rapidjson::Value& cfg = document["intersection"];

			const auto readColor = [](const rapidjson::Value& v, COLORREF& out)
			{
				if (v.IsArray() && v.Size() == 3 && v[0].IsInt() && v[1].IsInt() && v[2].IsInt())
					out = RGB(v[0].GetInt(), v[1].GetInt(), v[2].GetInt());
			};

			if (cfg.HasMember("able_color")) readColor(cfg["able_color"], intersectionAbleColor);
			if (cfg.HasMember("set_color")) readColor(cfg["set_color"], intersectionSetColor);

			// "list": { "EBBR": { "25R": ["A1", "B2"], "19": [...] } }
			if (cfg.HasMember("list") && cfg["list"].IsObject())
			{
				for (const auto& apt : cfg["list"].GetObject())
				{
					if (!apt.value.IsObject()) continue;

					for (const auto& rwy : apt.value.GetObject())
					{
						if (!rwy.value.IsArray()) continue;

						for (const auto& entry : rwy.value.GetArray())
						{
							if (entry.IsString()) intersectionList[apt.name.GetString()][rwy.name.GetString()].push_back(entry.GetString());
						}
					}
				}
			}
		}
	}
}

void BeluxPlugin::OnFlightPlanFlightPlanDataUpdate(CFlightPlan FlightPlan)
{
	// route / destination / engines may have changed (refiled flight plan): suggest again
	if (procedureAssigner != nullptr && FlightPlan.IsValid())
		procedureAssigner->invalidate(FlightPlan.GetCallsign());
}

void BeluxPlugin::ProcessFlightPlans()
{
	for (EuroScopePlugIn::CRadarTarget rt = this->RadarTargetSelectFirst(); rt.IsValid(); rt = this->
	     RadarTargetSelectNext(rt))
	{
		EuroScopePlugIn::CRadarTargetPositionData pos = rt.GetPosition();
		EuroScopePlugIn::CFlightPlan fp = rt.GetCorrelatedFlightPlan();

		if (!fp.IsValid()) continue;

		string dep_airport = fp.GetFlightPlanData().GetOrigin();
		string callsign = fp.GetCallsign();

		if (isAutoActive(dep_airport) && isIfr(fp)) // VFR aircraft are never handled by auto mode
		{
			// auto mode: SID/RWY (existing suggestion logic) + CCAMS squawk + sync marker
			autoProcess(fp, dep_airport);
		}

		if (!activeAirports.contains(dep_airport)
			|| !fp.IsValid() || !fp.GetCorrelatedRadarTarget().IsValid()
			// OR flightplan has not been loaded/correleted correctly?
			|| processed.contains(callsign)
			|| (strcmp(fp.GetTrackingControllerId(), "") != 0 && !fp.GetTrackingControllerIsMe())
			// OR aircraft is tracked (with exception of aircraft tracked by current controller)
			|| fp.GetCorrelatedRadarTarget().GetGS() > 5 // OR moving: Ground speed > 5knots
			|| fp.GetCorrelatedRadarTarget().GetPosition().GetPressureAltitude() > 1500
			// OR flying: Altitude > 1500 feet
			|| fp.GetCorrelatedRadarTarget().GetPosition().GetPressureAltitude() == 0)
		{
			// OR altitude == 0 -> uncorrelated? alitude should never be zero
			continue; // THEN SKIP 
		}
		processed.insert(callsign);

		if (function_set_initial_climb)
		{
			//Saftey check: only set CFL once
			int CFL = 0;
			if (dep_airport == "EBBR" || dep_airport == "EBOS" || dep_airport == "EBLG")
			{
				if (QNH[dep_airport] == 0)
				{
					// QNH unknown: fetch it in the background and handle this aircraft again on a later pass
					requestMetar(dep_airport);
					processed.erase(callsign);
					continue;
				}

				if (QNH[dep_airport] > 995)
				{
					CFL = 6000;
				}
				else if (QNH[dep_airport] > 959)
				{
					CFL = 7000;
				}
				else
				{
					CFL = 8000;
				}
			}
			else if (dep_airport == "ELLX" || dep_airport == "EBCI")
			{
				CFL = 4000;
			}
			else if (dep_airport == "EBAW" || dep_airport == "EBKT")
			{
				CFL = 3000;
			}

			if (CFL > 0 && fp.GetFlightPlanData().GetFinalAltitude() > CFL && fp.GetControllerAssignedData().
				GetClearedAltitude() != CFL)
			{
				fp.GetControllerAssignedData().SetClearedAltitude(CFL);
			}
		}
	}
}

void BeluxPlugin::OnFlightPlanDisconnect(CFlightPlan FlightPlan)
{
	{
		const string cs = FlightPlan.GetCallsign();
		requests.erase(cs);
		groundTrack.erase(cs);
		squawkRequested.erase(cs);
		squawkManual.erase(cs);
		sync.remove(cs);
		intersections.erase(cs);
		squawkQueue.erase(std::remove(squawkQueue.begin(), squawkQueue.end(), cs), squawkQueue.end());
	}
	// always: with initial climb switched off at disconnect time, a reused callsign would never get its CFL
	processed.erase(FlightPlan.GetCallsign());
	utils.forget(FlightPlan.GetCallsign()); // cached mach values
	procedureAssigner->on_disconnect(FlightPlan);
}

void BeluxPlugin::OnNewMetarReceived(const char* sStation, const char* sFullMetar)
{
	if (function_set_initial_climb)
	{
		ProcessMETAR(sStation, sFullMetar);
	}
}

void BeluxPlugin::ProcessMETAR(string airport, string metar)
{
    /*
    This does make us save too many METARs, but let's not get too bothered with that, it's a few extra bytes.
    */
	// QNH group: a whole word "Q" + 4 digits, e.g. Q1013 (a plain find("Q") also hit weather groups like +SQ)
	size_t pos = 0;
	while (pos < metar.size())
	{
		while (pos < metar.size() && std::isspace(static_cast<unsigned char>(metar[pos]))) ++pos;
		const size_t start = pos;
		while (pos < metar.size() && !std::isspace(static_cast<unsigned char>(metar[pos]))) ++pos;

		const size_t len = pos - start;
		if (len >= 5 && metar[start] == 'Q' &&
			std::all_of(metar.begin() + start + 1, metar.begin() + start + 5, [](unsigned char ch) { return std::isdigit(ch) != 0; }) &&
			(len == 5 || metar[start + 5] == '='))
		{
			QNH[airport] = std::stoi(metar.substr(start + 1, 4));
			printDebugMessage("CFL", "SET " + airport + " Q" + to_string(QNH[airport]));
			return;
		}
	}
}

void BeluxPlugin::OnFunctionCall(int FunctionId, const char* sItemString, POINT Pt, RECT Area)
{
	switch (FunctionId)
	{
	case TagDefinitions::function_gate_refresh:
		if (function_fetch_gates)
			FetchAndProcessGates();
		break;
	case TagDefinitions::function_auto_assign:
		autoAssign(FlightPlanSelectASEL());
		break;
	case TagDefinitions::function_request_menu:
		openRequestMenu(FlightPlanSelectASEL(), Area);
		break;
	case TagDefinitions::function_request_pick:
		{
			CFlightPlan fp = FlightPlanSelectASEL();
			if (fp.IsValid()) applyRequest(fp, sItemString);
		}
		break;
	case TagDefinitions::function_intersection_set:
		openIntersectionMenu(FlightPlanSelectASEL(), Area, true);
		break;
	case TagDefinitions::function_intersection_able:
		openIntersectionMenu(FlightPlanSelectASEL(), Area, false);
		break;
	case TagDefinitions::function_intersection_set_pick:
	case TagDefinitions::function_intersection_able_pick:
		{
			// popup list entry or result of the "Custom" edit field
			const bool set = (FunctionId == TagDefinitions::function_intersection_set_pick);
			const string pick = sItemString;
			CFlightPlan fp = FlightPlanSelectASEL();

			if (!fp.IsValid() || pick.empty() || pick == "NO RWY" || pick == "NO INTS") break;

			if (pick == "Custom")
			{
				OpenPopupEdit(Area, FunctionId, "");
				break;
			}

			applyIntersection(fp, pick == "Clear" ? string() : pick, set);
		}
		break;
	}
}

void BeluxPlugin::OnTimer(int Counter)
{
	processBackgroundTasks(); // results of finished downloads

	sync.processQueue(this);

	if (!ccamsLoaded && Counter % 30 == 0) detectExternalPlugins(); // CCAMS may be loaded after us

	// the controller list only changes every few seconds on the network: rebuild it every 5 s, not every second
	if (Counter % 5 == 0) refreshControllers();
	enforceLowestStation();
	processSquawkQueue();

	if (function_fetch_gates && (Counter % DATA_RETENTION_LENGTH == 0))
	{
		FetchAndProcessGates();
	}

	if (Counter % 5 == 0)
	{
		ProcessFlightPlans();
	}

	if (function_mach_visualisation && (Counter % (30 * 60) == 0))
	{
		requestWeatherFile();
	}

	/*
	 * Every ten seconds, retry LARA, only if 0 entries are loaded
	 */
	if ((Counter % 10) == 0 && procedureAssigner->area_rules_count() < 1)
	{
		if (procedureAssigner->setup_lara() < 1)
		{
			// say it once, not every 10 seconds
			if (!laraWarned) printMessage("SID", "Could not parse LARA");
			laraWarned = true;
		}
		else
		{
			DisplayUserMessage("Belux Plugin", "SID", "Areas loaded", true, true, false, false, false);
			procedureAssigner->reprocess_all(); // suggestions made without the areas are stale
		}
	}
}

void BeluxPlugin::OnAirportRunwayActivityChanged(void)
{
	getActiveRunways();
	procedureAssigner->set_runways(&activeDepRunways, &activeArrRunways);
	procedureAssigner->reprocess_all();
}

/** Starts a gate download in the background (at most one at a time). The result is applied by ApplyGates. */
void BeluxPlugin::FetchAndProcessGates()
{
	if (!function_fetch_gates || versionState == VersionState::Pending || !apiAllowed() || gateFetchInFlight) return;

	gateFetchInFlight = true;
	const int timeout = timeout_value;
	runInBackground([timeout] { return GetGateInfo(timeout); }, [this](const string& body, const string& error)
	{
		gateFetchInFlight = false;
		if (!error.empty())
		{
			showHttpsError(error);
			return;
		}
		if (DEBUG_print) printDebugMessage("API", "received: " + body);
		if (function_fetch_gates && apiAllowed()) ApplyGates(body); // may have been switched off meanwhile
	});
}

void BeluxPlugin::ApplyGates(const string& json)
{
	gatePlanner.parse_json(json);
	for (auto& [cs, entry] : gatePlanner.gate_list)
	{
		EuroScopePlugIn::CFlightPlan fp = FlightPlanSelect(cs.c_str());
		if (!fp.IsValid()) continue; // not in our list (yet): nothing to annotate

		if (entry.gate_has_changed)
		{
			//---GATE Change detected------
			if (on_gate_change)
			{
				const string message = cs + " ==> " + entry.gate;
				const bool blink = on_gate_change > 1;
				DisplayUserMessage("Belux Plugin", "GATE CHANGE", message.c_str(),
				                   blink, blink, blink, blink, blink);
			}
			entry.color = RGB(50, 205, 50);
		}

		auto assigned = fp.GetControllerAssignedData();
		if (entry.gate != assigned.GetFlightStripAnnotation(4))
		{
			assigned.SetFlightStripAnnotation(4, entry.gate.c_str());
		}
	}
}

void BeluxPlugin::OnGetTagItem(CFlightPlan FlightPlan, CRadarTarget RadarTarget,
                               int ItemCode, int TagData,
                               char sItemString[16], int* pColorCode,
                               COLORREF* pRGB, double* pFontSize)
{
	const size_t buf_size = 16;
	// Only work on tag items we actually care about.
	switch (ItemCode)
	{
	case TagDefinitions::item_intersection_able:
	case TagDefinitions::item_intersection_cleared:
		{
			if (!FlightPlan.IsValid()) break;

			// two independent items: yellow = aircraft is able to use the intersection, green = cleared to it
			const bool cleared = (ItemCode == TagDefinitions::item_intersection_cleared);
			const auto entry = intersections.find(FlightPlan.GetCallsign());
			const string value = (entry == intersections.end()) ? string() : (cleared ? entry->second.second : entry->second.first);

			if (!value.empty())
			{
				(*pColorCode) = EuroScopePlugIn::TAG_COLOR_RGB_DEFINED;
				(*pRGB) = cleared ? intersectionSetColor : intersectionAbleColor;
				strncpy_s(sItemString, buf_size, value.c_str(), buf_size - 1);
			}
			else if (activeAirports.contains(string(FlightPlan.GetFlightPlanData().GetOrigin())) && RadarTarget.GetGS() < 50)
			{
				// placeholder so the item stays clickable on the ground
				(*pColorCode) = EuroScopePlugIn::TAG_COLOR_RGB_DEFINED;
				(*pRGB) = RGB(150, 150, 150);
				strcpy_s(sItemString, buf_size, "-");
			}
		}
		break;

	case TagDefinitions::item_request:
	case TagDefinitions::item_request_timer:
		{
			if (!FlightPlan.IsValid()) break;

			const string reqCallsign = FlightPlan.GetCallsign();
			const auto req = requests.find(reqCallsign);

			if (req == requests.end())
			{
				if (ItemCode == TagDefinitions::item_request &&
					activeAirports.contains(string(FlightPlan.GetFlightPlanData().GetOrigin())) && RadarTarget.GetGS() < 50)
				{
					// placeholder so the item stays clickable on the ground
					(*pColorCode) = EuroScopePlugIn::TAG_COLOR_RGB_DEFINED;
					(*pRGB) = RGB(150, 150, 150);
					strcpy_s(sItemString, buf_size, "-");
				}
				break;
			}

			(*pColorCode) = EuroScopePlugIn::TAG_COLOR_RGB_DEFINED;

			if (ItemCode == TagDefinitions::item_request)
			{
				// request letter + place in the queue, e.g. S1 = first in the startup queue
				(*pRGB) = RGB(255, 255, 255);
				const string text = string(1, req->second.letter) + std::to_string(requestPosition(reqCallsign));
				strncpy_s(sItemString, buf_size, text.c_str(), buf_size - 1);
			}
			else
			{
				const long long nowSec = chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count();
				const int minutes = static_cast<int>((std::clamp)((nowSec - req->second.time) / 60, 0LL, 999LL)); // clock skew of other controllers

				if (minutes >= request_warning_minutes) (*pRGB) = RGB(255, 70, 70);
				else if (minutes >= request_caution_minutes) (*pRGB) = RGB(255, 220, 0);
				else (*pRGB) = RGB(190, 190, 190);

				const string text = std::to_string(minutes) + "m";
				strncpy_s(sItemString, buf_size, text.c_str(), buf_size - 1);
			}
		}
		break;

	case TagDefinitions::vspeed:
		{
			const auto pos = RadarTarget.GetPosition();
			const auto prev = RadarTarget.GetPreviousPosition(pos);
			const auto delta = pos.GetPressureAltitude() - prev.GetPressureAltitude();
			const auto dt = prev.GetReceivedTime() - pos.GetReceivedTime();
			const auto val = dt != 0 ? delta * 60 / dt : 0;
			if (abs(val) >= vspeed_threshold)
			{
				// yes yes no rounding idc
				// width set to 3, because the sign is counted as a digit...
				snprintf(sItemString, buf_size, "%+03d", val / 100);
			}
		}
		break;
	case TagDefinitions::item_mach_number:
		if (!function_mach_visualisation)
			break;

		{
			if (!FlightPlan.IsValid()) break;
			const auto rt = FlightPlan.GetCorrelatedRadarTarget();
			if (!rt.IsValid()) break;

			const auto position = rt.GetPosition();
			const int gs = rt.GetGS();
			if (gs <= 0) break;

			const int FL = position.GetFlightLevel() / 100;
			const auto coordinate = position.GetPosition();
			const auto result = utils.calculate_mach(FlightPlan.GetCallsign(), FL, gs, rt.GetTrackHeading(),
			                                         coordinate.m_Latitude, coordinate.m_Longitude);
			const double mach = get<0>(result);
			const int ias = (int)get<1>(result);
			if (ias <= 0)
				break; // no weather data (yet)

			if (FL < 245)
			{
				snprintf(sItemString, buf_size, "/%d", ias);
			}
			else
			{
				// ".785/290": mach without the leading 0
				char machText[16];
				snprintf(machText, sizeof(machText), "%.3f", mach);
				snprintf(sItemString, buf_size, "%s/%d", machText + 1, ias);
			}
		}
		break;

	case TagDefinitions::item_gate_assign:
		if (!function_fetch_gates)
			break;
		{
			const string cs = FlightPlan.GetCallsign();
			if (gatePlanner.gate_list.contains(cs))
			{
				if (gatePlanner.gate_list[cs].color != NULL)
				{
					(*pColorCode) = EuroScopePlugIn::TAG_COLOR_RGB_DEFINED;
					(*pRGB) = gatePlanner.gate_list[cs].color;
				}

				const string gateItem = gatePlanner.gate_list[cs].gate + (gatePlanner.gate_list[cs].suggest25R
					                                                          ? "*"
					                                                          : "");
				strncpy_s(sItemString,buf_size, gateItem.c_str(), buf_size - 1);
			}
		}
		break;

	case TagDefinitions::item_proc_suggestion:
		{
			const auto maybe_suggestion = procedureAssigner->suggest(FlightPlan, true);

			if (!maybe_suggestion.has_value())
			{
				strcpy_s(sItemString, 16, "?"); // Indicate an error case
				break;
			}

			const auto suggestion = maybe_suggestion.value();

			const string route = FlightPlan.GetFlightPlanData().GetRoute();
			if (suggestion.rwy != string(FlightPlan.GetFlightPlanData().GetDepartureRwy())
				|| string(FlightPlan.GetFlightPlanData().GetSidName()) != suggestion.sid)
			{
				(*pColorCode) = EuroScopePlugIn::TAG_COLOR_INFORMATION;
			}
			else
			{
				(*pColorCode) = EuroScopePlugIn::TAG_COLOR_NON_CONCERNED;
			}


			const string text = suggestion.sid + "/" + suggestion.rwy;
			strncpy_s(sItemString, buf_size, text.c_str(), buf_size - 1);
		}
		break;
	}
}

void BeluxPlugin::runInBackground(std::function<std::string()> work, TaskDone done)
{
	backgroundTasks.push_back({ std::async(std::launch::async, std::move(work)), std::move(done) });
}

void BeluxPlugin::processBackgroundTasks()
{
	// take the finished tasks out first: a callback may start new tasks or show a message box
	std::list<BackgroundTask> finished;
	for (auto it = backgroundTasks.begin(); it != backgroundTasks.end();)
	{
		const auto next = std::next(it);
		if (it->result.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			finished.splice(finished.end(), backgroundTasks, it);
		}
		it = next;
	}

	for (auto& task : finished)
	{
		string body;
		string error;
		try
		{
			body = task.result.get();
		}
		catch (const exception& e)
		{
			error = e.what();
			if (error.empty()) error = "unknown error";
		}
		catch (...)
		{
			error = "unknown error";
		}
		if (task.done) task.done(body, error);
	}
}

void BeluxPlugin::showHttpsError(const string& error)
{
	DisplayUserMessage("Belux Plugin", "HTTPS error", error.c_str(), true, true, true, false, false);
}

void BeluxPlugin::requestMetar(const string& airport)
{
	if (metarInFlight.contains(airport)) return;
	metarInFlight.insert(airport);

	const int timeout = timeout_value;
	runInBackground([airport, timeout] { return GetAirportInfo(airport, timeout); },
	                [this, airport](const string& body, const string& error)
	{
		metarInFlight.erase(airport);
		if (!error.empty())
		{
			showHttpsError(error);
		}
		else
		{
			if (DEBUG_print) printDebugMessage("API", "received: " + body);
			ProcessMETAR(airport, body);
		}

		// still unknown: mark as failed so the CFL falls back like before (ES' own METARs still update it)
		if (QNH[airport] == 0) QNH[airport] = -1;
	});
}

void BeluxPlugin::requestWeatherFile()
{
	if (weatherFetchInFlight) return;
	weatherFetchInFlight = true;

	runInBackground(&BeluxUtil::download_weather_file, [this](const string& body, const string& error)
	{
		weatherFetchInFlight = false;
		string problem = error;
		if (problem.empty())
		{
			try
			{
				printDebugMessage("API", "fetched weather file " + utils.load_weather_file(body));
				return;
			}
			catch (const exception& e)
			{
				problem = e.what();
			}
		}
		printMessage("Mach", "Could not load the weather file: " + problem);
	});
}

string BeluxPlugin::GetAirportInfo(const string& airport, int timeout_ms)
{
	return BeluxUtil::http_request("metar.vatsim.net", "/search_metar.php?id=" + airport, true, "GET", "", "", timeout_ms);
}

void BeluxPlugin::printDebugMessage(const string& function, const string& message)
{
	if (DEBUG_print)
		DisplayUserMessage(string("Belux Plugin DEBUG - " + function).c_str(), "DEBUG", message.c_str(), true, true,
		                   true, true, true);
}

void BeluxPlugin::printMessage(const string& topic, const string& message)
{
	DisplayUserMessage("Belux Plugin", topic.c_str(), message.c_str(), true, true, true, true, true);
}

string BeluxPlugin::GetLatestPluginVersion(int timeout_ms)
{
	return BeluxUtil::http_request("api.beluxvacc.org", "/belux-gate-manager-api/version/plugin", true, "GET", "", "",
	                               timeout_ms);
}

std::string BeluxPlugin::GetGateInfo(int timeout_ms)
{
	return BeluxUtil::http_request("api.beluxvacc.org", "/belux-gate-manager-api/get_all_assigned_gates/", true, "GET",
	                               "", "", timeout_ms);
}

void BeluxPlugin::getActiveRunways()
{
	map<string, vector<string>> active_dep_runways;
	map<string, vector<string>> active_arr_runways;
	set<string> active_airports;

	for (CSectorElement ad = SectorFileElementSelectFirst(SECTOR_ELEMENT_AIRPORT); ad.IsValid(); ad =
	     SectorFileElementSelectNext(ad, SECTOR_ELEMENT_AIRPORT))
	{
		if (ad.IsElementActive(false, 0) && ad.IsElementActive(true, 0))
		{
			active_airports.emplace(ad.GetName());
		}
	}

	// Auto load the airport config on ASR opened.
	for (CSectorElement rwy = SectorFileElementSelectFirst(SECTOR_ELEMENT_RUNWAY);
	     rwy.IsValid();
	     rwy = SectorFileElementSelectNext(rwy, SECTOR_ELEMENT_RUNWAY))
	{
		const auto ad_name = boost::trim_copy(string(rwy.GetAirportName()));
		if (!active_airports.contains(ad_name))
		{
			continue; // Inactive AD
		}

		if (rwy.IsElementActive(true, 0))
		{
			active_dep_runways[ad_name].push_back(rwy.GetRunwayName(0));
		}
		if (rwy.IsElementActive(false, 0))
		{
			active_arr_runways[ad_name].push_back(rwy.GetRunwayName(0));
		}

		if (rwy.IsElementActive(true, 1))
		{
			active_dep_runways[ad_name].push_back(rwy.GetRunwayName(1));
		}
		if (rwy.IsElementActive(false, 1))
		{
			active_arr_runways[ad_name].push_back(rwy.GetRunwayName(1));
		}
	}

	if (DEBUG_print)
	{
		for (const auto& dep_config : active_dep_runways)
		{
			printDebugMessage(
				"RWY", "Dep " + dep_config.first + ": " + reduce(dep_config.second.begin(), dep_config.second.end(),
				                                                 string("")));
		}
		for (const auto& arr_config : active_arr_runways)
		{
			printDebugMessage(
				"RWY", "Arr " + arr_config.first + ": " + reduce(arr_config.second.begin(), arr_config.second.end(),
				                                                 string("")));
		}
	}

	activeAirports = active_airports;
	activeArrRunways = active_arr_runways;
	activeDepRunways = active_dep_runways;
}

string BeluxPlugin::SwapGate(const string& callsign, const string& gate, int timeout_ms)
{
	// form encoded: a gate typed with a space, '&' or '=' must not break the body
	const string body = "callsign=" + urlEncode(callsign) + "&gate_id=" + urlEncode(gate);
	const string headers = "Content-Type: application/x-www-form-urlencoded\r\n"
		"Authorization: " AUTH_SECRET "\r\n";

	return BeluxUtil::http_request("api.beluxvacc.org", "/belux-gate-manager-api/swap_gate/", true, "POST", headers, body,
	                               timeout_ms);
}

bool BeluxPlugin::OnCompileCommand(const char* sCommandLine)
{
	string buffer{sCommandLine};
	if (boost::algorithm::starts_with(sCommandLine, ".belux help"))
	{
		printMessage("-", "Belux CLI");
		printMessage("-", ".belux reload                          - reload json config");
		printMessage("-", ".belux fresh-sid                       - Clear SID cache");
		printMessage("-", ".belux auto [ICAO ...]                 - toggle auto mode (SID/RWY + CCAMS squawk), lowest station only");
		printMessage("-", ".belux sync                           - re-send clearance flags, ground states, requests, intersections of the named airports (.belux sync EBBR)");
		printMessage("-", ".belux gate(on/off)                    - enable/disable gate assignment");
		printMessage("-", ".belux climb(on/off)                   - enable/disable initial climb assignment");
		printMessage("-", ".belux mach(on/off)                    - enable/disable mach visualisation");
		printMessage("-", ".belux timeout <integer>               - set the API timeout value");
		printMessage("-", ".belux refreshgates                    - refresh gates from the API");
		printMessage("-", ".belux setgate <gate>                  - assign gate to selected aircraft");
		printMessage("-", ".belux alert_gates <blink|quiet|none>  - toggle flashing on gate reassignment");
		return true;
	}


	if (boost::algorithm::starts_with(sCommandLine, ".belux auto"))
	{
		handleAutoCommand(buffer);
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux sync"))
	{
		vector<string> tokens;
		boost::split(tokens, buffer, boost::is_any_of(" "), boost::token_compress_on);

		set<string> airports; // tokens[0] = ".belux", tokens[1] = "sync", rest = airports
		for (size_t i = 2; i < tokens.size(); ++i)
		{
			if (!tokens[i].empty()) airports.insert(upperCopy(tokens[i]));
		}

		if (airports.empty())
		{
			// never sync automatically for all airports
			printMessage("Sync", "Please name the airport(s) to sync, e.g. .belux sync EBBR");
			return true;
		}

		resyncStates(airports);
		return true;
	}
	if (boost::algorithm::starts_with(sCommandLine, ".belux reload"))
	{
		loadJSONconfig();
		printMessage("Config", "reloaded JSON config file...");
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux pfp"))
	{
		ProcessFlightPlans();
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux setgate") || boost::algorithm::starts_with(
		sCommandLine, ".bsg"))
	{
		if (ControllerMyself().GetFacility() >= 3 || DEBUG_print)
		{
			bool longcmd = boost::algorithm::starts_with(sCommandLine, ".belux setgate");
			// ".belux setgate A1" / ".bsg A1": everything after the command word, without surrounding spaces
			string gate = boost::trim_copy(longcmd ? buffer.substr(strlen(".belux setgate")) : buffer.substr(strlen(".bsg")));

			string selected_callsign = RadarTargetSelectASEL().GetCallsign();
			if (selected_callsign != "" && gate != "")
			{
				if (!apiAllowed())
				{
					printMessage("Gate assignment", "API-based functions are disabled: please update the Belux plugin.");
					return true;
				}

				// sent in the background, the result is shown when the API has answered
				const int timeout = timeout_value;
				runInBackground([selected_callsign, gate, timeout] { return SwapGate(selected_callsign, gate, timeout); },
				                [this, selected_callsign, gate](const string&, const string& error)
				{
					string message;
					if (error.empty())
					{
						message = selected_callsign + " succesfully assigned to gate " + gate;
						gatePlanner.gate_list[selected_callsign].gate = gate;
						gatePlanner.gate_list[selected_callsign].isFetched = true;

						EuroScopePlugIn::CFlightPlan fp = FlightPlanSelect(selected_callsign.c_str());
						if (fp.IsValid()) fp.GetControllerAssignedData().SetFlightStripAnnotation(4, gate.c_str());
					}
					else
					{
						showHttpsError(error);
						message = "Something went wrong when trying to assign gate " + gate + "  to " + selected_callsign;
					}
					printMessage("Gate assignment", message);
				});
				return true;
			}
		}
		return false;
	}
	if (boost::algorithm::starts_with(sCommandLine, ".belux gateon") || boost::algorithm::starts_with(
		sCommandLine, ".belux gateoff"))
	{
		function_fetch_gates = (buffer.erase(0, 11) == "on");
		if (function_fetch_gates && !apiAllowed())
		{
			printMessage("Functionalities", "Gate assignment stays disabled: please update the Belux plugin.");
			return true;
		}
		printMessage("Functionalities", "Gate assignment " + string(function_fetch_gates ? "enabled" : "disabled"));
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux climbon") || boost::algorithm::starts_with(
		sCommandLine, ".belux climboff"))
	{
		function_set_initial_climb = (buffer.erase(0, 12) == "on");
		printMessage("Functionalities",
		             "Initial climb assignement " + string(function_set_initial_climb ? "enabled" : "disabled"));
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux machon") || boost::algorithm::starts_with(
		sCommandLine, ".belux machoff"))
	{
		function_mach_visualisation = (buffer.erase(0, 11) == "on");
		printMessage("Functionalities",
		             "Mach visualisation " + string(function_mach_visualisation ? "enabled" : "disabled"));
		if (function_mach_visualisation)
			requestWeatherFile();
		else
			utils.clear_weather(); // the weather file is large, don't keep it in memory unused
		return true;
	}
	if (boost::algorithm::starts_with(sCommandLine, ".belux machupdate"))
	{
		requestWeatherFile();
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux debugon") || boost::algorithm::starts_with(
			sCommandLine, ".dbgon")
		|| boost::algorithm::starts_with(sCommandLine, ".belux debugoff") || boost::algorithm::starts_with(
			sCommandLine, ".dbgoff"))
	{
		DEBUG_print = (buffer == ".dbgon" || buffer.erase(0, 12) == "on");
		printMessage("Functionalities", "Debug mode " + string(DEBUG_print ? "enabled" : "disabled"));
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux timeout"))
	{
		string buffer{sCommandLine};
		buffer.erase(0, 15);
		try
		{
			timeout_value = stoi(buffer);
			printMessage("Functionalities", "Set timeout to " + std::to_string(timeout_value));
			return true;
		}
		catch (exception& e)
		{
			return false;
		}
	}
	if (boost::algorithm::starts_with(sCommandLine, ".belux refreshgates") || boost::algorithm::starts_with(
		sCommandLine, ".rf"))
	{
		if (function_fetch_gates)
			FetchAndProcessGates();
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux fresh-sid"))
	{
		procedureAssigner->reprocess_all();
		return true;
	}

	if (boost::algorithm::starts_with(sCommandLine, ".belux alert_gates"))
	{
		string value = buffer.erase(0, string(".belux alert_gates ").length());
		if (value == "blink")
		{
			on_gate_change = 2;
			printMessage("Functionalities", "Alert on gate change: blink");
		}
		else if (value == "quiet")
		{
			on_gate_change = 1;
			printMessage("Functionalities", "Alert on gate change: quiet");
		}
		else if (value == "none")
		{
			on_gate_change = 0;
			printMessage("Functionalities", "Alert on gate change: none");
		}
		else
		{
			printMessage("Functionalities", "Alert on gate change: invalid (default blink)");
		}

		return true;
	}

	return false;
}


// ===========================================================================
// Auto mode, squawk and sync
// ===========================================================================

bool BeluxPlugin::isMyselfController()
{
	auto me = ControllerMyself();
	return me.IsValid() && me.IsController();
}

void BeluxPlugin::refreshControllers()
{
	map<string, map<string, int>> fresh;

	auto me = ControllerMyself();
	const string myCallsign = me.IsValid() ? string(me.GetCallsign()) : string();

	for (CController c = ControllerSelectFirst(); c.IsValid(); c = ControllerSelectNext(c))
	{
		if (!c.IsController()) continue;

		const string cs = c.GetCallsign();
		if (cs == myCallsign) continue;

		const int facility = c.GetFacility();
		if (facility < 2) continue; // ATIS / observers / FSS don't count (2 DEL, 3 GND, 4 TWR, 5 APP, 6 CTR)

		// airports the station covers: the ICAO in its callsign (ICAO_xxx) and everything listed in the built-in coverage list,
		// e.g. EBBR_APP also covers EBAW and EBCI, so it counts as lower station there
		if (cs.size() >= 5 && cs[4] == '_') fresh[cs.substr(0, 4)][cs] = facility;

		for (const auto& [pattern, airports] : COVERAGE)
		{
			if (!globMatch(pattern, cs)) continue;

			for (const string& airport : airports) fresh[airport][cs] = facility;
		}
	}

	airportControllers = std::move(fresh);
}

/**
 * Same rule as vSID's AirportData::hasLowerAtc, reduced to facility levels:
 * toActivate == false: another station with a LOWER facility is online (running auto mode has to stop)
 * toActivate == true : another station with a lower OR EQUAL facility is online (auto mode can't be started)
 */
bool BeluxPlugin::hasLowerAtc(const string& icao, bool toActivate)
{
	auto me = ControllerMyself();
	if (!me.IsValid()) return true;

	const int myFacility = me.GetFacility();
	const auto it = airportControllers.find(icao);
	if (it == airportControllers.end()) return false;

	for (const auto& [callsign, facility] : it->second)
	{
		if (toActivate ? facility <= myFacility : facility < myFacility) return true;
	}
	return false;
}

bool BeluxPlugin::enableAuto(const string& icao)
{
	refreshControllers(); // decide on the current list, not one up to 5 s old

	if (!activeDepRunways.contains(icao))
	{
		printMessage("Auto", "[" + icao + "] is not an active departure airport.");
		return false;
	}

	if (!isMyselfController())
	{
		printMessage("Auto", "Auto mode can only be used when connected as a controller.");
		return false;
	}

	if (hasLowerAtc(icao, true))
	{
		string list;
		const int myFacility = ControllerMyself().GetFacility();
		for (const auto& [callsign, facility] : airportControllers[icao])
		{
			if (facility > myFacility) continue; // higher level stations don't block
			if (!list.empty()) list += " | ";
			list += callsign;
		}
		printMessage("Auto", "[" + icao + "] Cannot activate auto mode. Lower or same level controller online: " + list);
		return false;
	}

	autoAirports.insert(icao);
	procedureAssigner->reprocess_all();
	if (!ccamsLoaded)
	{
		printMessage("Auto", "[" + icao + "] CCAMS was not detected, squawks will not be assigned automatically.");
	}
	return true;
}

/** The client lost its connection: only auto mode is switched off. Shared data (requests, intersections, ...) is kept. */
void BeluxPlugin::handleDisconnect()
{
	if (!autoAirports.empty())
	{
		autoAirports.clear();
		printMessage("Auto", "Disconnected. Auto mode disabled.");
	}
}

/** Runs every second: auto mode stops as soon as a lower station shows up or the airport is no longer active. */
void BeluxPlugin::enforceLowestStation()
{
	const bool connected = (GetConnectionType() != EuroScopePlugIn::CONNECTION_TYPE_NO);

	if (wasConnected && !connected) handleDisconnect();
	wasConnected = connected;

	for (auto it = autoAirports.begin(); it != autoAirports.end();)
	{
		const string icao = *it;

		if (!isMyselfController() || !activeDepRunways.contains(icao))
		{
			printMessage("Auto", "[" + icao + "] Disabling auto mode. Airport is no longer active or you are not a controller.");
			it = autoAirports.erase(it);
		}
		else if (hasLowerAtc(icao, false))
		{
			printMessage("Auto", "[" + icao + "] Disabling auto mode. A lower level controller is online.");
			it = autoAirports.erase(it);
		}
		else
		{
			++it;
		}
	}
}

void BeluxPlugin::handleAutoCommand(const string& commandLine)
{
	vector<string> tokens;
	boost::split(tokens, commandLine, boost::is_any_of(" "), boost::token_compress_on);

	set<string> targets; // tokens[0] = ".belux", tokens[1] = "auto", rest = airports
	for (size_t i = 2; i < tokens.size(); ++i)
	{
		if (!tokens[i].empty()) targets.insert(upperCopy(tokens[i]));
	}

	if (targets.empty())
	{
		for (const auto& [icao, runways] : activeDepRunways) targets.insert(icao);
	}

	if (targets.empty())
	{
		printMessage("Auto", "No active departure airports.");
		return;
	}

	string summary;
	for (const string& icao : targets)
	{
		bool on;
		if (autoAirports.contains(icao))
		{
			autoAirports.erase(icao);
			on = false;
		}
		else if (enableAuto(icao)) on = true;
		else continue; // reason already printed

		if (!summary.empty()) summary += " | ";
		summary += "[" + icao + "] Automode [" + (on ? "ON" : "OFF") + "]";
	}

	if (!summary.empty()) printMessage("Auto", summary);
}

/** Ground + not tracked by someone else + correlated. (Same idea as ProcedureAssigner::should_process.) */
bool BeluxPlugin::isGroundAndMine(CFlightPlan& fp)
{
	if (!fp.IsValid() || !isIfr(fp)) return false; // VFR: no squawk from auto mode

	auto rt = fp.GetCorrelatedRadarTarget();
	if (!rt.IsValid()) return false;

	if (strcmp(fp.GetTrackingControllerId(), "") != 0 && !fp.GetTrackingControllerIsMe()) return false;

	const int alt = rt.GetPosition().GetPressureAltitude();
	if (alt > 1500 || alt == 0) return false;

	return rt.GetGS() <= 50;
}

void BeluxPlugin::autoProcess(CFlightPlan& fp, const string& adep)
{
	const string callsign = fp.GetCallsign();
	const string oldScratch = fp.GetControllerAssignedData().GetScratchPadString();

	// process_flight_plan skips plans with clearance flag, tracked by others, already carrying a SID, etc.
	if (const auto sid = procedureAssigner->process_flight_plan(fp, false); sid.has_value())
	{
		printDebugMessage("AUTO", callsign + " auto assigned " + sid->sid + "/" + sid->rwy);

		// tell the other controllers that auto mode set this (they warn / back off when two stations auto-assign)
		auto me = ControllerMyself();
		if (me.IsValid())
		{
			sync.add(callsign, string(AUTO_TAG) + me.GetCallsign(), oldScratch);
		}
	}

	queueSquawk(fp);
}

/** Another controller announced an auto assignment. */
/**
 * Tag function "Auto SID + squawk": does for one aircraft what auto mode does (SID/RWY according to the SID
 * assigner, squawk from CCAMS), independent of auto mode being active. No marker is sent to other controllers.
 */
void BeluxPlugin::autoAssign(CFlightPlan fp)
{
	if (!fp.IsValid()) return;

	const string callsign = fp.GetCallsign();
	const string adep = fp.GetFlightPlanData().GetOrigin();

	if (!isIfr(fp))
	{
		printDebugMessage("AUTO", callsign + ": VFR aircraft are not handled.");
		return;
	}

	if (!activeDepRunways.contains(adep))
	{
		printDebugMessage("AUTO", callsign + ": [" + adep + "] is not an active departure airport.");
		return;
	}

	if (const auto sid = procedureAssigner->process_flight_plan(fp, false); sid.has_value())
	{
		printDebugMessage("AUTO", callsign + " assigned " + sid->sid + "/" + sid->rwy);
	}
	else
	{
		printDebugMessage("AUTO", callsign + ": SID/RWY not changed (already assigned, clearance given, tracked by someone else, not on the ground or no matching SID).");
	}

	const string squawk = fp.GetControllerAssignedData().GetSquawk();

	if (!(squawk.empty() || squawk == "0000" || squawk == "1234"))
	{
		printDebugMessage("AUTO", callsign + ": already has squawk " + squawk + ".");
	}
	else if (!ccamsLoaded)
	{
		printDebugMessage("AUTO", callsign + ": CCAMS was not detected, no squawk requested.");
	}
	else if (!isGroundAndMine(fp))
	{
		printDebugMessage("AUTO", callsign + ": no squawk requested (not on the ground or tracked by someone else).");
	}
	else
	{
		queueSquawk(fp, true);
	}
}
void BeluxPlugin::onAutoMarker(CFlightPlan& fp, const string& sender)
{
	auto me = ControllerMyself();
	if (!me.IsValid()) return;

	const string myCallsign = me.GetCallsign();
	if (sender.empty() || sender == myCallsign) return; // own echo

	const string adep = fp.GetFlightPlanData().GetOrigin();
	if (!autoAirports.contains(adep)) return;

	printMessage("Auto", string(fp.GetCallsign()) + " was assigned a SID/RWY by auto mode of " + sender);

	// Two stations in auto mode for the same airport: the higher level backs off, on equal level the
	// alphabetically later callsign backs off, so both sides reach the same decision.
	// facility of the sender: from the controller list, otherwise ask ES (a station not listed for this airport)
	int senderFacility = -1;
	if (const auto apt = airportControllers.find(adep); apt != airportControllers.end())
	{
		if (const auto other = apt->second.find(sender); other != apt->second.end()) senderFacility = other->second;
	}
	if (senderFacility < 0)
	{
		auto senderController = ControllerSelect(sender.c_str());
		if (senderController.IsValid()) senderFacility = senderController.GetFacility();
	}
	if (senderFacility < 0) return;

	const int myFacility = me.GetFacility();
	if (senderFacility < myFacility || (senderFacility == myFacility && sender < myCallsign))
	{
		autoAirports.erase(adep);
		printMessage("Auto", "[" + adep + "] Disabling auto mode. " + sender + " is already running auto mode.");
	}
}

// ---------------------------------------------------------------------------
// squawk via CCAMS
// ---------------------------------------------------------------------------

void BeluxPlugin::detectExternalPlugins()
{
	HANDLE process = GetCurrentProcess();
	HMODULE modules[1024];
	DWORD needed = 0;

	if (!EnumProcessModules(process, modules, sizeof(modules), &needed)) return;

	size_t count = needed / sizeof(HMODULE);
	if (count > 1024) count = 1024;

	for (size_t i = 0; i < count; ++i)
	{
		char name[MAX_PATH] = { 0 };
		if (!GetModuleFileNameExA(process, modules[i], name, MAX_PATH)) continue;

		string lower = name;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

		if (lower.find("ccams.dll") != string::npos)
		{
			if (!ccamsLoaded) printDebugMessage("AUTO", "CCAMS plugin detected");
			ccamsLoaded = true;
		}
	}
}

void BeluxPlugin::queueSquawk(CFlightPlan& fp, bool manual)
{
	if (!ccamsLoaded || !isGroundAndMine(fp)) return;

	const string squawk = fp.GetControllerAssignedData().GetSquawk();
	if (!(squawk.empty() || squawk == "0000" || squawk == "1234")) return; // never overwrite an existing squawk

	const string callsign = fp.GetCallsign();
	const auto now = chrono::steady_clock::now();

	// don't spam CCAMS, retry only after a minute if the squawk is still missing
	// (the manual function ignores this limit)
	if (!manual)
	{
		if (const auto it = squawkRequested.find(callsign); it != squawkRequested.end() && now - it->second < chrono::seconds(60)) return;
	}

	if (manual) squawkManual.insert(callsign);
	squawkRequested[callsign] = now;
	if (std::find(squawkQueue.begin(), squawkQueue.end(), callsign) == squawkQueue.end())
	{
		squawkQueue.push_back(callsign);
	}
}

/** Runs every second. CCAMS gets one request every 2 seconds (like vSID), one aircraft per request. */
void BeluxPlugin::processSquawkQueue()
{
	if (squawkQueue.empty()) return;

	const auto now = chrono::steady_clock::now();
	if (now - lastSquawkTP < chrono::seconds(2)) return;

	const string callsign = squawkQueue.front();
	squawkQueue.pop_front();
	const bool manual = (squawkManual.erase(callsign) > 0);

	CFlightPlan fp = FlightPlanSelect(callsign.c_str());
	if (!fp.IsValid() || !isGroundAndMine(fp)) return;

	if (!manual && !isAutoActive(fp.GetFlightPlanData().GetOrigin())) return; // auto mode was switched off meanwhile

	const string squawk = fp.GetControllerAssignedData().GetSquawk();
	if (!(squawk.empty() || squawk == "0000" || squawk == "1234")) return; // someone else was faster

	if (callCcamsSquawk(callsign))
	{
		lastSquawkTP = now;
		printDebugMessage("AUTO", callsign + " requested squawk from CCAMS");
	}
}

bool BeluxPlugin::callCcamsSquawk(const string& callsign)
{
	if (screens.empty())
	{
		if (!noScreenWarned)
		{
			printMessage("Auto", "Squawk assignment needs an open radar screen (ASR). No screen found, squawks are not assigned.");
			noScreenWarned = true;
		}
		return false;
	}
	noScreenWarned = false;

	// ES only allows calling other plugins' tag functions via a radar screen. 871 = CCAMS "auto assign squawk".
	// ES selects the aircraft the tag function is started for, so remember the current selection and restore it
	CFlightPlan previousSelection = FlightPlanSelectASEL();

	(*screens.begin())->StartTagFunction(callsign.c_str(), "CCAMS", EuroScopePlugIn::TAG_ITEM_TYPE_CALLSIGN,
	                                     callsign.c_str(), "CCAMS", 871, POINT(), RECT());

	if (previousSelection.IsValid()) SetASELAircraft(previousSelection);
	return true;
}

// ---------------------------------------------------------------------------
// requests + sync receiving
// ---------------------------------------------------------------------------

bool BeluxPlugin::isIfr(CFlightPlan& fp)
{
	if (!fp.IsValid()) return false;

	const string type = fp.GetFlightPlanData().GetPlanType();
	return type == "I" || type == "Y"; // Y = IFR first
}

/** Place in the queue: number of earlier requests of the same type at the same airport, + 1. */
int BeluxPlugin::requestPosition(const string& callsign) const
{
	const auto mine = requests.find(callsign);
	if (mine == requests.end()) return 0;

	int position = 1;
	for (const auto& [other, req] : requests)
	{
		if (other == callsign || req.type != mine->second.type || req.adep != mine->second.adep) continue;

		if (req.time < mine->second.time || (req.time == mine->second.time && other < callsign)) ++position;
	}
	return position;
}

/**
 * True if the state the request waits for is already reached: clearance flag set (clearance), ES ground state or
 * GroundRadar status STUP / PUSH / TAXI / DEPA. Such a request would never be cleared, because requests are
 * cleared when the state changes.
 */
bool BeluxPlugin::requestFulfilled(CFlightPlan& fp, const string& type)
{
	if (type == "clearance") return fp.GetClearenceFlag();

	const string state = fp.GetGroundState();

	std::optional<BeluxGroundStatus> tracked;
	if (const auto it = groundTrack.find(fp.GetCallsign()); it != groundTrack.end()) tracked = it->second.status;

	const auto reached = [&](const char* esState, BeluxGroundStatus status)
	{
		return state == esState || (tracked.has_value() && *tracked == status);
	};

	if (type == "startup") return reached("STUP", BeluxGroundStatus::Stup);
	if (type == "pushback") return reached("PUSH", BeluxGroundStatus::Push);
	if (type == "taxi") return reached("TAXI", BeluxGroundStatus::Taxi);
	if (type == "departure") return reached("DEPA", BeluxGroundStatus::Takeoff);

	return false;
}

void BeluxPlugin::openRequestMenu(CFlightPlan fp, RECT area)
{
	if (!fp.IsValid()) return;
	if (!activeAirports.contains(string(fp.GetFlightPlanData().GetOrigin()))) return;

	const int pickId = TagDefinitions::function_request_pick;

	OpenPopupList(area, "REQ", 1);
	AddPopupListElement("No Req", "No Req", pickId, false, EuroScopePlugIn::POPUP_ELEMENT_NO_CHECKBOX, false, false);

	for (const auto& kind : REQUEST_KINDS)
	{
		// a request whose state was already reached can't be requested (it would never be cleared)
		const bool done = requestFulfilled(fp, kind.type);

		AddPopupListElement(kind.label, kind.label, pickId, false, EuroScopePlugIn::POPUP_ELEMENT_NO_CHECKBOX, done, false);
	}
}

/** Stores the request locally and sends it to the other controllers. "No Req" removes it. */
void BeluxPlugin::applyRequest(CFlightPlan fp, const string& label)
{
	if (!fp.IsValid()) return;

	const string callsign = fp.GetCallsign();
	const string adep = fp.GetFlightPlanData().GetOrigin();
	const string oldScratch = fp.GetControllerAssignedData().GetScratchPadString();

	if (label == "No Req")
	{
		requests.erase(callsign);
		sync.add(callsign, string(REQ_TAG) + "NONE/0", oldScratch);
		return;
	}

	const RequestKind* kind = requestKindByLabel(label);
	if (kind == nullptr || requestFulfilled(fp, kind->type)) return;

	if (!activeAirports.contains(adep))
	{
		printMessage("Request", "[" + adep + "] is not an active airport, can't set request.");
		return;
	}

	const string type = kind->type;

	long long time = chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count();

	if (const auto existing = requests.find(callsign); existing != requests.end())
	{
		if (existing->second.type == type) return; // already requested, keep the original time
	}

	requests[callsign] = Request{ type, kind->letter, time, adep };
	sync.add(callsign, string(REQ_TAG) + type + "/" + std::to_string(time), oldScratch);
}

/**
 * Remembers clearance flag and ground status changes. EuroScope keeps the clearance flag and its own ground state,
 * but not the GroundRadar statuses (ONFREQ, DE-ICE, LINEUP, ...), which only arrive as scratch pad strings.
 */
void BeluxPlugin::trackGroundState(CFlightPlan& fp, int dataType)
{
	std::optional<bool> cleared;
	std::optional<BeluxGroundStatus> status;

	switch (dataType)
	{
	case EuroScopePlugIn::CTR_DATA_TYPE_CLEARENCE_FLAG:
		cleared = fp.GetClearenceFlag();
		break;
	case EuroScopePlugIn::CTR_DATA_TYPE_SCRATCH_PAD_STRING:
		status = statusFromString(upperCopy(boost::trim_copy(string(fp.GetControllerAssignedData().GetScratchPadString()))));
		break;
	case EuroScopePlugIn::CTR_DATA_TYPE_GROUND_STATE:
		status = statusFromString(fp.GetGroundState());
		break;
	default:
		return;
	}

	if (!cleared.has_value() && !status.has_value()) return;

	const string callsign = fp.GetCallsign();
	auto& track = groundTrack[callsign];

	if (cleared.has_value()) track.cleared = *cleared;
	if (status.has_value()) track.status = *status;

	// nothing worth remembering
	if (!track.cleared && track.status.value_or(BeluxGroundStatus::NoState) == BeluxGroundStatus::NoState)
	{
		groundTrack.erase(callsign);
	}
}

/**
 * .belux sync <ICAO ...> - replays everything the other controllers might have missed (e.g. after a reconnect):
 * clearance flags and ground statuses of aircraft on the ground (like the "Sync" plugin), plus our requests and intersections.
 */
void BeluxPlugin::resyncStates(const set<string>& airports)
{
	size_t aircraftSynced = 0;
	size_t requestsSent = 0;
	size_t intersectionsSent = 0;
	size_t squawksSent = 0;

	// clearance flags + ground statuses (same aircraft filter as the "Sync" plugin)
	// first: the bursts decide the scratch pad to restore, requests / intersections of the same aircraft reuse it
	for (CFlightPlan fp = FlightPlanSelectFirst(); fp.IsValid(); fp = FlightPlanSelectNext(fp))
	{
		if (!airports.contains(string(fp.GetFlightPlanData().GetOrigin()))) continue;
		if (fp.GetDistanceFromOrigin() > 5.0) continue;

		auto rt = fp.GetCorrelatedRadarTarget();
		if (!rt.IsValid() || rt.GetGS() > 60) continue;

		const char* tracking = fp.GetTrackingControllerCallsign();
		if (tracking != nullptr && *tracking != '\0') continue; // someone is tracking it, not on the ground list anymore

		const string callsign = fp.GetCallsign();
		const auto tracked = groundTrack.find(callsign);

		// stored values first, fall back to what ES knows itself (e.g. state set before the plugin was loaded)
		const bool cleared = (tracked != groundTrack.end() && tracked->second.cleared) || fp.GetClearenceFlag();

		std::optional<BeluxGroundStatus> status;
		if (tracked != groundTrack.end()) status = tracked->second.status;
		if (!status.has_value()) status = statusFromString(fp.GetGroundState());
		if (status.has_value() && *status == BeluxGroundStatus::NoState) status.reset();

		// assigned squawk (ASSR): written again with the same value so ES can send it to the other controllers
		const string assignedSquawk = fp.GetControllerAssignedData().GetSquawk();
		if (!(assignedSquawk.empty() || assignedSquawk == "0000" || assignedSquawk == "1234"))
		{
			fp.GetControllerAssignedData().SetSquawk(assignedSquawk.c_str());
			++squawksSent;
		}

		std::vector<std::string> writes;
		if (cleared) writes.emplace_back("CLEA");
		if (status.has_value()) writes.emplace_back(statusToScratch(*status));
		if (writes.empty()) continue;

		// don't "restore" a stale status keyword: if the old scratch pad is one, keep the newest value instead
		const string oldScratch = fp.GetControllerAssignedData().GetScratchPadString();
		const string oldUpper = upperCopy(boost::trim_copy(oldScratch));
		const bool oldIsKeyword = statusFromString(oldUpper).has_value() || oldUpper == "CLEA" || oldUpper == "NOTC";

		sync.addBurst(callsign, writes, oldIsKeyword ? writes.back() : oldScratch);
		++aircraftSynced;
	}

	// requests
	for (const auto& [callsign, req] : requests)
	{
		if (!airports.contains(req.adep)) continue;

		CFlightPlan fp = FlightPlanSelect(callsign.c_str());
		if (!fp.IsValid()) continue;

		sync.add(callsign, string(REQ_TAG) + req.type + "/" + std::to_string(req.time),
		         fp.GetControllerAssignedData().GetScratchPadString());
		++requestsSent;
	}

	// intersections
	for (const auto& [callsign, entry] : intersections)
	{
		CFlightPlan fp = FlightPlanSelect(callsign.c_str());
		if (!fp.IsValid() || !airports.contains(string(fp.GetFlightPlanData().GetOrigin()))) continue;

		const string scratch = fp.GetControllerAssignedData().GetScratchPadString();
		if (!entry.first.empty()) { sync.add(callsign, string(INT_TAG) + "A_" + entry.first, scratch); ++intersectionsSent; }
		if (!entry.second.empty()) { sync.add(callsign, string(INT_TAG) + "S_" + entry.second, scratch); ++intersectionsSent; }
	}

	printMessage("Sync", "Synced " + std::to_string(aircraftSynced) + " aircraft (clearance flag / ground status), "
	                         + std::to_string(squawksSent) + " squawk(s), " + std::to_string(requestsSent) + " request(s), " + std::to_string(intersectionsSent) + " intersection(s).");
}

// ---------------------------------------------------------------------------
// runway intersections ("holding points")
// ---------------------------------------------------------------------------

/** Popup list with the intersections configured for the departure runway of the selected aircraft. */
void BeluxPlugin::openIntersectionMenu(CFlightPlan fp, RECT area, bool set)
{
	if (!fp.IsValid()) return;
	if (!activeAirports.contains(string(fp.GetFlightPlanData().GetOrigin()))) return;

	const string adep = fp.GetFlightPlanData().GetOrigin();
	const string rwy = fp.GetFlightPlanData().GetDepartureRwy();
	const int pickId = set ? TagDefinitions::function_intersection_set_pick : TagDefinitions::function_intersection_able_pick;

	OpenPopupList(area, set ? "Set Int" : "Able Int", 1);

	bool listed = false;

	if (rwy.empty())
	{
		AddPopupListElement("NO RWY", "NO RWY", pickId, false, EuroScopePlugIn::POPUP_ELEMENT_NO_CHECKBOX, true, false);
		listed = true;
	}
	else if (const auto apt = intersectionList.find(adep); apt != intersectionList.end())
	{
		if (const auto list = apt->second.find(rwy); list != apt->second.end())
		{
			for (const string& name : list->second)
			{
				AddPopupListElement(name.c_str(), name.c_str(), pickId, false, EuroScopePlugIn::POPUP_ELEMENT_NO_CHECKBOX, false, false);
				listed = true;
			}
		}
	}

	if (!listed)
	{
		AddPopupListElement("NO INTS", "NO INTS", pickId, false, EuroScopePlugIn::POPUP_ELEMENT_NO_CHECKBOX, true, false);
	}

	AddPopupListElement("Custom", "Custom", pickId, false, EuroScopePlugIn::POPUP_ELEMENT_NO_CHECKBOX, false, true);
	AddPopupListElement("Clear", "Clear", pickId, false, EuroScopePlugIn::POPUP_ELEMENT_NO_CHECKBOX, false, true);
}

/** Stores the intersection locally and sends it to the other controllers. Empty name clears it. */
void BeluxPlugin::applyIntersection(CFlightPlan fp, const string& rawName, bool set)
{
	if (!fp.IsValid()) return;

	const string callsign = fp.GetCallsign();
	const string name = upperCopy(boost::trim_copy(rawName));

	if (!name.empty() && (name.size() > 5 || !std::all_of(name.begin(), name.end(), [](unsigned char ch) { return std::isalnum(ch) != 0; })))
	{
		printMessage("Intersection", "Invalid intersection [" + name + "]. Use up to 5 letters/digits.");
		return;
	}

	// able (first) and cleared (second) are independent, an empty name clears only the chosen one
	auto& entry = intersections[callsign];
	(set ? entry.second : entry.first) = name;
	if (entry.first.empty() && entry.second.empty()) intersections.erase(callsign);

	const string message = string(set ? "S_" : "A_") + (name.empty() ? "NONE" : name);
	sync.add(callsign, string(INT_TAG) + message, fp.GetControllerAssignedData().GetScratchPadString());
}
void BeluxPlugin::OnFlightPlanControllerAssignedDataUpdate(CFlightPlan FlightPlan, int DataType)
{
	if (!FlightPlan.IsValid()) return;

	trackGroundState(FlightPlan, DataType); // remember clearance flag / ground status for .belux sync

	if (DataType == EuroScopePlugIn::CTR_DATA_TYPE_CLEARENCE_FLAG)
	{
		// IFR clearance given -> the clearance request is done
		if (FlightPlan.GetClearenceFlag())
		{
			const auto pending = requests.find(FlightPlan.GetCallsign());
			if (pending != requests.end() && pending->second.type == "clearance") requests.erase(pending);
		}
		return;
	}

	if (DataType == EuroScopePlugIn::CTR_DATA_TYPE_GROUND_STATE)
	{
		const string callsign = FlightPlan.GetCallsign();
		const string state = FlightPlan.GetGroundState();

		// departing: the intersections are no longer relevant (same as vSID)
		if (state == "DEPA") intersections.erase(callsign);

		// a request is fulfilled when its ground state is set (same rules as vSID)
		if (const auto pending = requests.find(callsign); pending != requests.end())
		{
			const string& type = pending->second.type;

			if ((state == "STUP" && type == "startup") ||
				(state == "PUSH" && type == "pushback") ||
				(state == "TAXI" && type == "taxi") ||
				(state == "DEPA" && (type == "departure" || type == "clearance")))
			{
				requests.erase(pending);
			}
		}
		return;
	}

	if (DataType != EuroScopePlugIn::CTR_DATA_TYPE_SCRATCH_PAD_STRING) return;

	sync.update(FlightPlan); // releases our own pending sync message when the echo arrives

	const string callsign = FlightPlan.GetCallsign();
	const string scratch = upperCopy(FlightPlan.GetControllerAssignedData().GetScratchPadString());

	if (const auto value = tagValue(scratch, REQ_TAG); value.has_value())
	{
		// "<type>/<time>" or "NONE/0"
		const size_t slash = value->find('/');
		if (slash != string::npos)
		{
			const string type = value->substr(0, slash);

			if (type == "NONE")
			{
				requests.erase(callsign);
			}
			else if (const RequestKind* kind = requestKindByType(type); kind != nullptr)
			{
				const string adep = FlightPlan.GetFlightPlanData().GetOrigin();

				if (activeAirports.contains(adep))
				{
					try
					{
						requests[callsign] = Request{ kind->type, kind->letter, std::stoll(value->substr(slash + 1)), adep };
					}
					catch (const std::exception&) {}
				}
			}
		}
	}

	if (const auto value = tagValue(scratch, INT_TAG); value.has_value())
	{
		// "A_<INT>" = able, "S_<INT>" = cleared, "NONE" as name clears that one
		if (value->size() > 2 && (*value)[1] == '_' && ((*value)[0] == 'A' || (*value)[0] == 'S'))
		{
			const string name = value->substr(2);
			auto& entry = intersections[callsign];
			((*value)[0] == 'S' ? entry.second : entry.first) = (name == "NONE") ? string() : name;
			if (entry.first.empty() && entry.second.empty()) intersections.erase(callsign);
		}
	}
	if (const auto sender = tagValue(scratch, AUTO_TAG); sender.has_value())
	{
		onAutoMarker(FlightPlan, *sender);
	}
}

CRadarScreen* BeluxPlugin::OnRadarScreenCreated(const char* sDisplayName, bool NeedRadarContent, bool GeoReferenced,
                                                bool CanBeSaved, bool CanBeCreated)
{
	return new BeluxScreen(this);
}
BeluxPlugin* gpMyPlugin = NULL;

void __declspec (dllexport) EuroScopePlugInInit(EuroScopePlugIn::CPlugIn** ppPlugInInstance)
{
	// create the instance
	*ppPlugInInstance = gpMyPlugin = new BeluxPlugin();
}


//---EuroScopePlugInExit-----------------------------------------------

void __declspec (dllexport) EuroScopePlugInExit(void)
{
	// delete the instance
	delete gpMyPlugin;
}
