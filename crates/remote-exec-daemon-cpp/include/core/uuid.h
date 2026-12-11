#pragma once

#include <string>

std::string generate_uuid();
bool is_canonical_uuid(const std::string& value);
