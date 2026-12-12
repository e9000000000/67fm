#pragma once

#include <string>

// A filesystem folder, virtual root, or folder inside a ZIP. Archive locations are
// serialized as `C:\path\archive.zip\inner\folder`, which is also what the
// address bar accepts.
struct Location {
    bool archive = false;
    bool recycleBin = false;
    bool thisPc = false;
    std::wstring fsPath;  // folder, archive path, or shell identifier for a virtual root
    std::wstring inner;   // inside the archive, backslash separated, no leading slash

    static Location RecycleBin();
    static Location ThisPc();
    static Location FileSystem(std::wstring path);
    static Location InArchive(std::wstring archivePath, std::wstring inner = {});

    std::wstring ToString() const;
    std::wstring DisplayName() const;
    std::wstring Join(const std::wstring& name) const;
    std::wstring ParentPath() const;  // display path of the parent, empty at root
    bool Up(Location& out) const;
    bool Equals(const Location& other) const;
    bool IsVirtual() const { return recycleBin || thisPc; }
    bool Valid() const { return !fsPath.empty(); }
};

bool ParseVirtualLocation(const std::wstring& text, Location& out);
bool ParseLocation(const std::wstring& text, Location& out, std::wstring& error);
std::wstring NormalizeInner(std::wstring inner);
