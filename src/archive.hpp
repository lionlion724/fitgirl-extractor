#ifndef FITGIRL_ARCHIVE_HPP
#define FITGIRL_ARCHIVE_HPP

#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>

#include "core.hpp"

namespace fg {

// Reads a FreeArc archive's directory block and returns its file list and sizes.
// Returns false and sets `error` if the format or control-block compressor is unsupported.
bool list_free_arc(const boost::filesystem::path & archive, std::vector<archive_entry> & entries, std::string & error);

} // namespace fg

#endif // FITGIRL_ARCHIVE_HPP
