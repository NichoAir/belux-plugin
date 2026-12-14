#pragma once
#include <time.h>
#include <Windows.h>

#include <iostream>
#include <string>
#include <algorithm>
#include <map>
#include <vector>
#include <cmath> 
#include <tuple>
#include <math.h>  
#include <fstream>
#include <streambuf>
#include <ostream>
#include <sstream>
#include <ctime>

#include <rapidjson/document.h>
#include <rapidjson/istreamwrapper.h>
#include <rapidjson/writer.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/ostreamwrapper.h>

using namespace std;
using namespace rapidjson;

class BeluxUtil
{
public:
    BeluxUtil();
    virtual ~BeluxUtil() {};

    int closest(std::vector<int> const& vec, int value);
    string closest_location(double lat, double lon);
    double haversine(double lat1, double lon1, double lat2, double lon2);
    tuple<double, double> calculate_mach(const string& callsign, int flightlevel, int gs, double hdg, double lat, double lon);
    /** Drops the cached mach value of a callsign (disconnect). */
    void forget(const string& callsign) { mach_timeout.erase(callsign); }
    /** Frees the weather data (mach visualisation switched off). */
    void clear_weather();

    /** Downloads the weather file. Worker thread safe (no member / EuroScope access), throws on failure. */
    static string download_weather_file();
    /** Parses a downloaded weather file (main thread). Throws on failure and keeps the old data. Returns the date string. */
    string load_weather_file(const string& json);


    string plugin_path;
    Document weatherdoc;
    bool weather_loaded = false;

    map<string, tuple<tuple<double,double>, time_t>> mach_timeout;
    time_t RETENTION = 1000;

    /**
     * HTTP(S) request via WinINet. Worker thread safe (no member / EuroScope access).
     * headers: "Name: value\r\n" lines. Throws std::runtime_error on failure or a status other than 200.
     */
    static string http_request(const string& host, const string& path, bool https, const string& method,
                               const string& headers, const string& body, int timeout_ms);

    map<string, tuple<double, double>> locations = {
        {"DVR",  {51.160,1.331}},
        {"KOK",  {51.103,2.623}},
        {"FERDI" , {50.877,3.591}},
        {"BUB" , {50.888,4.516}} ,
        {"TUTSO" , {50.506,5.207}} ,
        {"LENDO" , {50.606,6.239}} ,
        {"DIK" , {50.063,5.983}} ,
        {"MTZ" , {49.339,6.299}} ,
        {"POGOL" , {48.651,6.262}} ,
        {"FAMEN" , {49.912,5.146}} ,
        {"BELDI" , {50.032,2.931}} ,
        {"COA" , {51.359,2.889}} ,
        {"HELEN" , {51.197,3.758}} ,
        {"EBAW" , {51.187,4.462}} ,
        {"BROGY" , {51.164,5.469}} ,
        {"EHRD" , {51.809,4.712}} ,
        {"EDDL" , {51.255,6.684}} ,
        {"FLEXS" , {49.790,6.973}}
    };
};
