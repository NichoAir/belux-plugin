#include "pch.h"
#include "BeluxUtil.hpp"
#include <wininet.h>
#include <optional>
#include <memory>
#include <stdexcept>

#pragma comment(lib, "Wininet.lib")

using namespace std;
using namespace rapidjson;

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

BeluxUtil::BeluxUtil()
{
	char DllPathFile[_MAX_PATH];
	GetModuleFileNameA(HINSTANCE(&__ImageBase), DllPathFile, sizeof(DllPathFile));
	plugin_path = DllPathFile;
	plugin_path.resize(plugin_path.size() - strlen("Belux.dll"));
}

namespace
{
	struct InternetHandleCloser
	{
		void operator()(void* handle) const { if (handle != nullptr) InternetCloseHandle(handle); }
	};
	using InternetHandle = std::unique_ptr<void, InternetHandleCloser>;

	string failure(const string& what)
	{
		return what + " failed (error " + to_string(GetLastError()) + ")";
	}
}

/**
 * The one HTTP(S) client of the plugin (WinINet, part of Windows: no OpenSSL / curl in the DLL).
 * Runs on worker threads: no EuroScope calls, no members. Handles chunked answers, checks certificates for HTTPS.
 * Throws std::runtime_error on any failure, including a status other than 200.
 */
string BeluxUtil::http_request(const string& host, const string& path, bool https, const string& method,
                               const string& headers, const string& body, int timeout_ms)
{
	InternetHandle session(InternetOpenA("Belux Plugin", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0));
	if (!session) throw runtime_error(failure("Opening the internet session"));

	DWORD timeout = timeout_ms > 0 ? static_cast<DWORD>(timeout_ms) : 5000;
	InternetSetOptionA(session.get(), INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
	InternetSetOptionA(session.get(), INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
	InternetSetOptionA(session.get(), INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));

	InternetHandle connection(InternetConnectA(session.get(), host.c_str(),
	                                           https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT,
	                                           NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0));
	if (!connection) throw runtime_error(failure("Connecting to " + host));

	DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_UI;
	if (https) flags |= INTERNET_FLAG_SECURE;

	InternetHandle request(HttpOpenRequestA(connection.get(), method.c_str(), path.c_str(), NULL, NULL, NULL, flags, 0));
	if (!request) throw runtime_error(failure("Opening the request to " + host));

	if (!HttpSendRequestA(request.get(),
	                      headers.empty() ? NULL : headers.c_str(), static_cast<DWORD>(headers.size()),
	                      body.empty() ? NULL : const_cast<char*>(body.data()), static_cast<DWORD>(body.size())))
	{
		throw runtime_error(failure("Request to " + host));
	}

	DWORD status = 0;
	DWORD status_size = sizeof(status);
	if (!HttpQueryInfoA(request.get(), HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &status_size, NULL))
	{
		throw runtime_error(failure("Reading the answer of " + host));
	}
	if (status != 200)
	{
		throw runtime_error("HTTPS status: " + to_string(status) + " from " + host);
	}

	string output;
	char buffer[16 * 1024];
	DWORD bytes_read = 0;
	while (true)
	{
		if (!InternetReadFile(request.get(), buffer, sizeof(buffer), &bytes_read))
		{
			throw runtime_error(failure("Downloading from " + host));
		}
		if (bytes_read == 0) break;
		output.append(buffer, bytes_read);
	}
	return output;
}

string BeluxUtil::download_weather_file()
{
	// No EuroScope / member access here: this runs on a worker thread. Throws on failure.
	return http_request("www.wachters.be", "/windy/weather.json", false, "GET", "", "", 5000);
}

namespace
{
	/** Member lookup that never asserts: nullptr if obj is not an object or has no such member. */
	const rapidjson::Value* findMember(const rapidjson::Value& obj, const char* key)
	{
		if (!obj.IsObject()) return nullptr;
		const auto it = obj.FindMember(key);
		return it == obj.MemberEnd() ? nullptr : &it->value;
	}

	/** Weather values are strings in the file, accept plain numbers too. */
	std::optional<double> numberValue(const rapidjson::Value* v)
	{
		if (v == nullptr) return std::nullopt;
		if (v->IsNumber()) return v->GetDouble();
		if (!v->IsString()) return std::nullopt;
		try { return std::stod(v->GetString()); }
		catch (const std::exception&) { return std::nullopt; }
	}
}

string BeluxUtil::load_weather_file(const string& json)
{
	Document doc;
	if (doc.Parse<0>(json.c_str()).HasParseError() || !doc.IsObject())
	{
		throw runtime_error("weather.json could not be parsed succesfully.");
	}

	const rapidjson::Value* info = findMember(doc, "info");
	const rapidjson::Value* datestring = info ? findMember(*info, "datestring") : nullptr;
	const rapidjson::Value* data = findMember(doc, "data");
	if (datestring == nullptr || !datestring->IsString() || data == nullptr || !data->IsObject())
	{
		throw runtime_error("weather.json has an unexpected layout.");
	}

	const string date = datestring->GetString();
	weatherdoc.Swap(doc); // only replace the loaded data once the new file is known to be good
	weather_loaded = true;
	mach_timeout.clear(); // recalculate with the new data
	return date;
}

void BeluxUtil::clear_weather()
{
	Document empty;
	weatherdoc.Swap(empty); // the old data (and its allocator) go away with `empty`
	weather_loaded = false;
	mach_timeout.clear();
}

tuple<double, double> BeluxUtil::calculate_mach(const string& callsign, int flightlevel, int gs, double hdg, double lat,
                                                double lon)
{
	const time_t now = std::time(nullptr);
	const auto cached = mach_timeout.find(callsign);

	// recent value: reuse it
	if (cached != mach_timeout.end() && get<1>(cached->second) + 5 >= now)
		return get<0>(cached->second);

	// no usable weather data: keep the last value, or report 0 (caller shows nothing)
	const tuple<double, double> fallback = (cached != mach_timeout.end()) ? get<0>(cached->second) : tuple<double, double>(0.0, 0.0);
	if (!weather_loaded)
		return fallback;

	static const vector<int> possibleFL = {0, 1, 30, 50, 64, 2, 100, 3, 140, 4, 180, 5, 240, 6, 300, 340, 390};
	const int FL = closest(possibleFL, flightlevel);
	const string closest = closest_location(lat, lon);

	const rapidjson::Value* data = findMember(weatherdoc, "data");
	const rapidjson::Value* station = data ? findMember(*data, closest.c_str()) : nullptr;
	const rapidjson::Value* level = station ? findMember(*station, to_string(FL).c_str()) : nullptr;
	if (level == nullptr)
		return fallback;

	const auto kelvin = numberValue(findMember(*level, "T(K)"));
	const auto windheading = numberValue(findMember(*level, "windhdg"));
	const auto windspeed = numberValue(findMember(*level, "windspeed"));
	if (!kelvin || !windheading || !windspeed || *kelvin <= 0)
		return fallback;

	double LSS = 643.855 * (pow((*kelvin / 273.15), 0.5));
	double hdgdiff = abs(hdg - *windheading);
	double raddiff = (hdgdiff * M_PI) / 180;
	double cosval = cos(raddiff);
	double trueAS = gs + (cosval * *windspeed);
	double mach = trueAS / LSS;
	double IAS = trueAS / (1 + (flightlevel / 10) * 0.0175);

	mach_timeout[callsign] = { tuple<double, double>(mach, IAS), now };
	return get<0>(mach_timeout[callsign]);
}


double BeluxUtil::haversine(double lat1, double lon1, double lat2, double lon2)
{
	// distance between latitudes 
	// and longitudes 
	double dLat = (lat2 - lat1) *
		M_PI / 180.0;
	double dLon = (lon2 - lon1) *
		M_PI / 180.0;

	// convert to radians 
	lat1 = (lat1) * M_PI / 180.0;
	lat2 = (lat2) * M_PI / 180.0;

	// apply formulae 
	double a = pow(sin(dLat / 2), 2) +
		pow(sin(dLon / 2), 2) *
		cos(lat1) * cos(lat2);
	double rad = 6371;
	double c = 2 * asin(sqrt(a));
	return rad * c;
}

int BeluxUtil::closest(std::vector<int> const& vec, int value)
{
	int closest_value = 0;
	int difference = 9999;
	for (unsigned int i = 0; i < vec.size(); i++)
	{
		if (abs(vec[i] - value) < difference)
		{
			difference = abs(vec[i] - value);
			closest_value = vec[i];
		}
	}
	return closest_value;
}

string BeluxUtil::closest_location(double lat, double lon)
{
	string closest_location = "";
	double closest_distance = 9999999.999;
	map<string, tuple<double, double>>::iterator it;
	for (it = locations.begin(); it != locations.end(); it++)
	{
		double distance = haversine(get<0>(it->second), get<1>(it->second), lat, lon);
		if (distance < closest_distance)
		{
			closest_distance = distance;
			closest_location = it->first;
		}
	}
	return closest_location;
}
