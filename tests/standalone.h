#pragma once

// Standalone build without MESA, Kafka or cJSON. Only the test binary pre-includes this header.
#define TI_FEATURES_H_
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#define MAX_PATH_LEN 256
#define MAX_DOMAIN_LEN 128
#define DEFAULT_FIRST_N_PACKETS 10
#define MAX_FIRST_N_PACKETS 1024
#define DEFAULT_MAX_SEQ_LEN 5000
#define MAX(a,b) (((a) > (b)) ? (a) : (b))
#define MIN(a,b) (((a) < (b)) ? (a) : (b))
enum { DIR_UNKNOWN, DIR_FWD, DIR_BWD };
enum pkt_size_class { PKT_SIZE_SMALL, PKT_SIZE_MEDIUM, PKT_SIZE_LARGE };
enum stream_type { TCP, UDP };
class KafkaProducer;
struct cJSON {
    std::map<std::string, double> numbers;
    std::map<std::string, std::string> strings;
};
inline void cJSON_AddNumberToObject(cJSON* json, const char* key, double v) { json->numbers[key] = v; }
inline void cJSON_AddStringToObject(cJSON* json, const char* key, const char* value) { json->strings[key] = value; }
inline void cJSON_Delete(cJSON* json) { delete json; }
inline double cJSON_CreateNumber(double v) { return v; }
inline void cJSON_ReplaceItemInObject(cJSON* json, const char* key, double v) { json->numbers[key] = v; }
