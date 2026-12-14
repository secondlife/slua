#include "string.h"
#include <iostream>
#include <sstream>
#include <fstream>
#include <regex>
#include <iterator>
#include <list>
#include <unordered_map>
#include <vector>

#include "Luau/Common.h"
#include "Luau/LSLBuiltins.h"

#include "builtins_embedded.h"

using Luau::SLConstant;
using Luau::LSLIType;
using Luau::SLFunctionSignature;
using Luau::SLParam;

// Indexed by LSLIType, spelled the way builtins.txt does
static const char* const kTypeNames[] = {"void", "integer", "float", "string", "key", "vector", "rotation", "list"};
static_assert(std::size(kTypeNames) == Luau::LST_LIST + 1);

const char* Luau::lslTypeName(LSLIType type)
{
    return (size_t)type < std::size(kTypeNames) ? kTypeNames[type] : nullptr;
}

LSLIType Luau::lslTypeFromName(const char* name)
{
    if (name == nullptr)
        return LST_ERROR;
    for (size_t i = 0; i < std::size(kTypeNames); ++i)
    {
        if (strcmp(kTypeNames[i], name) == 0)
            return (LSLIType)i;
    }
    return LST_ERROR;
}

static std::unordered_map<std::string, SLConstant> sSLConstants = {};

static const char* const kKnownEventNames[] = {
#define LUAU_LSL_EVENT_NAME(name, str) str,
    LUAU_LSL_EVENTS(LUAU_LSL_EVENT_NAME)
#undef LUAU_LSL_EVENT_NAME
};
static_assert(std::size(kKnownEventNames) == Luau::LSLEvent::KnownCount - 1);

// Starts out as the enum's events, replaced by whatever builtins.txt lists
static std::vector<std::string> sLSLEventNames(std::begin(kKnownEventNames), std::end(kKnownEventNames));

static std::unordered_map<std::string, int> index_event_names(const std::vector<std::string>& names)
{
    std::unordered_map<std::string, int> indices;
    for (size_t i = 0; i < names.size(); ++i)
        indices.emplace(names[i], (int)i + 1);
    return indices;
}

// Normally I don't sanction use of statics like this, but I don't give a flexi about plumbing
// this through correctly everywhere.
static std::unordered_map<std::string, int> sLSLEventIndices = index_event_names(sLSLEventNames);
// Parallel to sLSLEventNames, but only as long as the leading run of names
// that came with parameters
static std::vector<std::vector<SLParam>> sLSLEventParams = {};
static std::unordered_map<std::string, SLFunctionSignature> sSLFunctions = {};
static bool sBuiltinsLoaded = false;
// This holds the allocations for the strings in the SLConstant instances
// We use a list because we don't want the values moving around in memory like a vector would do.
static std::list<std::string> sSLConstantStrings = {};

static const std::regex UUID_REGEX = std::regex("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$", std::regex::icase);


static LSLIType str_to_type(const std::string& str)
{
    LSLIType type = Luau::lslTypeFromName(str.c_str());
    if (type != Luau::LST_ERROR)
        return type;
    fprintf(stderr, "invalid type in builtins: %s\n", str.c_str());
    exit(EXIT_FAILURE);
    LUAU_UNREACHABLE();
}

// `name( type arg, type arg )`, as it follows an event or function line's
// leading word. False for a line that isn't shaped like that.
static bool parse_signature(const std::string& rest, std::string& name, std::vector<SLParam>& params)
{
    size_t name_start = rest.find_first_not_of(" \t");
    size_t name_end = rest.find_first_of(" \t(", name_start);
    size_t params_start = rest.find('(');
    size_t params_end = rest.rfind(')');
    if (name_start == std::string::npos || name_end == std::string::npos || params_start == std::string::npos || params_end == std::string::npos ||
        params_end < params_start)
        return false;
    name = rest.substr(name_start, name_end - name_start);

    std::istringstream params_stream(rest.substr(params_start + 1, params_end - params_start - 1));
    std::string param_text;
    while (std::getline(params_stream, param_text, ','))
    {
        std::istringstream param_stream(param_text);
        std::string type_name;
        SLParam param;
        if (!(param_stream >> type_name))
            continue;
        param_stream >> param.name;
        param.type = Luau::lslTypeFromName(type_name.c_str());
        if (param.type == Luau::LST_ERROR)
            return false;
        params.push_back(std::move(param));
    }
    return true;
}

// Helper to parse builtins from any input stream
static void parse_builtins(std::istream& stream, const char* source_name)
{
    std::vector<std::string> events;
    std::vector<std::vector<SLParam>> event_params;
    std::string line;
    while (std::getline(stream, line))
    {
        // ignore comment and blank lines
        if (!line.rfind("//", 0) || !line.rfind('\r', 0) || !line.rfind('\n', 0) || line.empty())
            continue;

        std::string line_type;
        std::istringstream iss(line);
        iss >> line_type;

        if (line_type == "event")
        {
            // `event name( args )`, and the file's order is the event's number
            std::string name;
            std::vector<SLParam> params;
            if (!parse_signature(line.substr(iss.tellg()), name, params))
            {
                fprintf(stderr, "error parsing %s: %s\n", source_name, line.c_str());
                exit(EXIT_FAILURE);
            }
            events.push_back(std::move(name));
            event_params.push_back(std::move(params));
            continue;
        }

        if (Luau::lslTypeFromName(line_type.c_str()) != Luau::LST_ERROR)
        {
            // `type llName( args )`. These lines used to be skipped unread,
            // so one that doesn't parse still is.
            SLFunctionSignature function;
            function.returnType = str_to_type(line_type);
            if (parse_signature(line.substr(iss.tellg()), function.name, function.params))
                sSLFunctions[function.name] = std::move(function);
            continue;
        }

        if (line_type != "const")
            continue;

        std::string ret_type, name, eq, value;
        iss >> ret_type >> name >> eq;
        if (eq != "=")
        {
            fprintf(stderr, "error parsing %s: %s\n", source_name, line.c_str());
            exit(EXIT_FAILURE);
        }

        // Nah, we don't want these defined.
        if (name == "TRUE" || name == "FALSE")
            continue;

        // Value is everything after the current stream position
        value = line.substr(iss.tellg());
        // Strip off any whitespace
        value = value.erase(value.find_last_not_of(" \n\r\t") + 1);
        value = value.erase(0, value.find_first_not_of(" \n\r\t"));

        LSLIType const_type = str_to_type(ret_type);
        SLConstant const_item;
        const_item.type = const_type;

#define CONST_PARSE_FAIL() fprintf(stderr, "couldn't parse value for '%s'\n", name.c_str()); exit(EXIT_FAILURE)

#define CONST_SSCANF(num, fmt, ...) \
if (sscanf(value.c_str(), (fmt), __VA_ARGS__) != num) { \
CONST_PARSE_FAIL(); \
}; do { } while (0)

        switch (const_type)
        {
        case Luau::LST_INTEGER:
        {
            int32_t const_val;
            CONST_SSCANF(1, "%d", &const_val);
            if (const_val == 0)
            {
                // Might be a hex constant
                sscanf(value.c_str(), "0x%x", &const_val);
            }
            const_item.valueInteger = (double)const_val;
            break;
        }
        case Luau::LST_FLOATINGPOINT:
        {
            float const_val;
            CONST_SSCANF(1, "%f", &const_val);
            const_item.valueNumber = const_val;
            break;
        }
        case Luau::LST_VECTOR:
        {
            float x, y, z;
            CONST_SSCANF(3, "<%f, %f, %f>", &x, &y, &z);
            const_item.valueVector[0] = x;
            const_item.valueVector[1] = y;
            const_item.valueVector[2] = z;
            break;
        }
        case Luau::LST_QUATERNION:
        {
            float x, y, z, w;
            CONST_SSCANF(4, "<%f, %f, %f, %f>", &x, &y, &z, &w);
            const_item.valueQuat[0] = x;
            const_item.valueQuat[1] = y;
            const_item.valueQuat[2] = z;
            const_item.valueQuat[3] = w;
            break;
        }
        case Luau::LST_STRING:
        case Luau::LST_KEY:
        {
            if (value[0] != '"' || value[value.length() - 1] != '"')
            {
                CONST_PARSE_FAIL();
            }

            // parse the escape codes out
            std::stringstream const_ss;
            for (size_t i = 1; i < value.length() - 1; ++i)
            {
                if (value[i] == '\\')
                {
                    ++i;
                    if (value[i] == 'n')
                        const_ss << '\n';
                    else
                        const_ss << value[i];
                }
                else
                    const_ss << value[i];
            }

            auto const_val = const_ss.str();
            if (std::regex_match(const_val, UUID_REGEX))
            {
                // This is something the sim would treat as a UUID constant even though it's a string in LSL.
                const_item.type = Luau::LST_KEY;
            }
            const auto &stored_str = sSLConstantStrings.emplace_back(const_val);
            const_item.stringLength = stored_str.length();
            const_item.valueString = stored_str.c_str();
            break;
        }
        default:
            continue;
        }
        sSLConstants[name] = const_item;
    }
#undef CONST_PARSE_FAIL
#undef CONST_SSCANF

    // The engine numbers events off this list, and assumes the ones it knows
    // sit where its enum says
    if (!events.empty() && !Luau::setLSLEventNames(events))
    {
        fprintf(stderr, "%s: events are not in the order LSLBuiltins.h expects\n", source_name);
        exit(EXIT_FAILURE);
    }
    if (!events.empty())
        sLSLEventParams = std::move(event_params);
}

// Called once at startup, not thread-safe.
// Loads constants into the map for the constant folder to use.
// If builtins_file is nullptr, uses embedded builtins data.
void luauSL_init_global_builtins(const char* builtins_file)
{
    sSLConstants.clear();
    sSLConstantStrings.clear();
    sSLFunctions.clear();

    if (builtins_file == nullptr)
    {
        // Use embedded builtins
        std::istringstream stream(EMBEDDED_BUILTINS);
        parse_builtins(stream, "<embedded>");
    }
    else
    {
        // Load from file
        std::ifstream file_stream(builtins_file);
        if (!file_stream)
        {
            fprintf(stderr, "couldn't open %s\n", builtins_file);
            exit(EXIT_FAILURE);
        }
        parse_builtins(file_stream, builtins_file);
    }
    sBuiltinsLoaded = true;
}

bool luauSL_builtins_loaded()
{
    return sBuiltinsLoaded;
}

const char* luauSL_default_builtins_text()
{
    return EMBEDDED_BUILTINS;
}

bool Luau::setLSLEventNames(const std::vector<std::string>& names)
{
    if (names.size() < std::size(kKnownEventNames))
        return false;
    for (size_t i = 0; i < std::size(kKnownEventNames); ++i)
    {
        if (names[i] != kKnownEventNames[i])
            return false;
    }
    // Parameters only describe the names they were parsed with
    size_t kept = 0;
    while (kept < sLSLEventParams.size() && kept < names.size() && names[kept] == sLSLEventNames[kept])
        ++kept;
    sLSLEventParams.resize(kept);

    sLSLEventNames = names;
    sLSLEventIndices = index_event_names(names);
    return true;
}

const std::vector<std::string>& Luau::getLSLEventNames()
{
    return sLSLEventNames;
}

int Luau::lslEventIndex(const char* name)
{
    if (name == nullptr)
        return 0;
    const auto& found = sLSLEventIndices.find(name);
    return found != sLSLEventIndices.end() ? found->second : 0;
}

const char* Luau::lslEventName(int index)
{
    if (index < 1 || (size_t)index > sLSLEventNames.size())
        return nullptr;
    return sLSLEventNames[index - 1].c_str();
}

const std::vector<SLParam>* Luau::lslEventParams(int index)
{
    if (index < 1 || (size_t)index > sLSLEventParams.size())
        return nullptr;
    return &sLSLEventParams[index - 1];
}

bool Luau::lslEventIsMulti(int index)
{
    const std::vector<SLParam>* params = lslEventParams(index);
    return params != nullptr && params->size() == 1 && (*params)[0].type == LST_INTEGER && (*params)[0].name == "num_detected";
}

const char* Luau::luauSL_detected_field(const SLFunctionSignature& signature)
{
    static const char prefix[] = "llDetected";
    const size_t prefix_len = sizeof(prefix) - 1;
    if (signature.name.size() <= prefix_len || signature.name.compare(0, prefix_len, prefix) != 0)
        return nullptr;
    if (signature.params.size() != 1 || signature.params[0].type != LST_INTEGER)
        return nullptr;
    return signature.name.c_str() + prefix_len;
}

const std::unordered_map<std::string, SLFunctionSignature>& Luau::luauSL_functions()
{
    return sSLFunctions;
}

const SLFunctionSignature* Luau::luauSL_find_function(const char* name)
{
    if (name == nullptr)
        return nullptr;
    const auto& found = sSLFunctions.find(name);
    return found != sSLFunctions.end() ? &found->second : nullptr;
}

const std::unordered_map<std::string, SLConstant>& Luau::luauSL_constants()
{
    return sSLConstants;
}

const SLConstant* Luau::luauSL_find_constant(const char* name)
{
    if (name == nullptr)
        return nullptr;
    const auto& const_iter = sSLConstants.find(name);
    return const_iter != sSLConstants.end() ? &const_iter->second : nullptr;
}
