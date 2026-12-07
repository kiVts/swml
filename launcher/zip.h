#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Extracts every entry of a .zip into dest (which must exist). false + error text on the first problem.
bool zip_extract(const std::wstring& zip, const std::wstring& dest, std::wstring& error);

struct ZipFolderResult {
    uint64_t files = 0;
    uint64_t zip_bytes = 0;
    std::vector<std::wstring> skipped; // files that could not be read (in use, removed meanwhile)
};
// Packs every file under folder (subfolders included) into a new .zip at zip, each named
// prefix/relative/path. Files that can't be read are left out and listed in result.skipped; the
// .zip itself is never packed, even when it is saved inside folder. Written next to zip first and
// moved over it at the end, so a failure leaves no half-written file. false + error text on failure.
bool zip_folder(const std::wstring& folder, const std::wstring& prefix, const std::wstring& zip,
                ZipFolderResult& result, std::wstring& error);
