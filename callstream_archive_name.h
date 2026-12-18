#pragma once

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <string>

namespace callstream_archive {

inline std::string unique_name(const std::string& timestamp) {
  static thread_local boost::uuids::random_generator generate_uuid;
  return timestamp + "-" + boost::uuids::to_string(generate_uuid()) + ".bin";
}

}  // namespace callstream_archive
