#pragma once

// JSON is used by test fixtures only; production wire types never include this.
#include "json.hpp"
using Json = nlohmann::json;
