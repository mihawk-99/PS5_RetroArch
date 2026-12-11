/* Copyright (C) 2026 Mihawk. SPDX-License-Identifier: GPL-3.0-or-later */
#include "ps5_romm.h"

extern "C"
{
#include <configuration.h>
#include <encodings/base64.h>
#include <features/features_cpu.h>
#include <formats/rxml.h>
#include <libretro.h>
#include <net/net_http.h>
#include <verbosity.h>
}

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace
{
constexpr std::string_view virtual_root = PS5_ROMM_ROOT;
constexpr std::string_view dav_path = "/api/sync/retroarch/";
constexpr std::string_view download_path = "/api/roms/";
constexpr std::string_view cache = "/app0/romm-cache";
constexpr size_t transfer_window = 4 * 1024 * 1024;
constexpr size_t listing_limit = 16 * 1024 * 1024;
constexpr retro_time_t idle_timeout = 30 * 1000 * 1000;

struct Account
{
    std::string origin;
    std::string authorization;
};

struct Entry
{
    std::string name;
    bool directory;
};

struct Directory
{
    std::vector<Entry> entries;
    size_t position = 0;
};

bool begins(std::string_view value, std::string_view prefix)
{
    return value.substr(0, prefix.size()) == prefix;
}

bool name_character(unsigned char ch)
{
    return ch >= 32 && ch != 127 && ch != '/' && ch != '\\' && ch != '#';
}

bool valid_name(std::string_view name)
{
    if (name.empty() || name.size() > 255 || name == "." || name == "..")
        return false;
    for (unsigned char ch : name)
        if (!name_character(ch))
            return false;
    return true;
}

bool components(std::string_view path, std::string_view &platform, std::string_view &file)
{
    if (path == virtual_root.substr(0, virtual_root.size() - 1))
        path = virtual_root;
    if (!begins(path, virtual_root))
        return false;
    path.remove_prefix(virtual_root.size());
    if (!path.empty() && path.back() == '/')
        path.remove_suffix(1);
    const size_t slash = path.find('/');
    platform = path.substr(0, slash);
    file = slash == std::string_view::npos ? std::string_view{} : path.substr(slash + 1);
    return path.empty() || (valid_name(platform) && (slash == path.npos || valid_name(file)));
}

bool account_origin(std::string &origin)
{
    const settings_t *settings = config_get_ptr();
    if (!settings || std::strcmp(settings->arrays.cloud_sync_driver, "webdav") != 0)
        return false;
    std::string_view url(settings->arrays.webdav_url);
    if (!begins(url, "https://"))
        return false;
    const size_t slash = url.find('/', 8);
    if (slash == url.npos || slash == 8 || url.substr(slash) != dav_path ||
        url.substr(8, slash - 8)
                .find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.:-[]") !=
            url.npos)
        return false;
    origin.assign(url.substr(0, slash));
    return settings->arrays.webdav_username[0] && settings->arrays.webdav_password[0];
}

bool read_account(Account &account)
{
    if (!account_origin(account.origin))
        return false;
    const settings_t *settings = config_get_ptr();
    const std::string credentials =
        std::string(settings->arrays.webdav_username) + ":" + settings->arrays.webdav_password;
    int length = 0;
    std::unique_ptr<char, decltype(&std::free)> encoded(
        base64(credentials.data(), static_cast<int>(credentials.size()), &length), std::free);
    if (!encoded)
        return false;
    account.authorization = "Authorization: Basic ";
    account.authorization.append(encoded.get(), static_cast<size_t>(length));
    account.authorization += "\r\n";
    return true;
}

std::string encode(std::string_view name)
{
    std::string result;
    constexpr char hex[] = "0123456789ABCDEF";
    for (unsigned char ch : name)
    {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
            ch == '.' || ch == '_' || ch == '-' || ch == '~')
            result += static_cast<char>(ch);
        else
        {
            result += '%';
            result += hex[ch >> 4];
            result += hex[ch & 15];
        }
    }
    return result;
}

int unhex(char ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    return -1;
}

std::string decode(std::string_view encoded)
{
    std::string result;
    for (size_t i = 0; i < encoded.size(); ++i)
    {
        char ch = encoded[i];
        if (ch == '%')
        {
            if (encoded.size() - i < 3)
                return {};
            const int high = unhex(encoded[i + 1]), low = unhex(encoded[i + 2]);
            if (high < 0 || low < 0)
                return {};
            ch = static_cast<char>(high * 16 + low);
            i += 2;
        }
        result += ch;
    }
    return valid_name(result) ? result : std::string{};
}

std::string collection(std::string_view platform)
{
    std::string result(dav_path);
    result += "roms/";
    if (!platform.empty())
        result += encode(platform) + "/";
    return result;
}

using Http = std::unique_ptr<http_t, decltype(&net_http_delete)>;

Http request(const Account &account, std::string_view path, const char *method,
             const std::string &headers, size_t limit)
{
    Http response(nullptr, net_http_delete);
    const std::string url = account.origin + std::string(path);
    auto *connection = net_http_connection_new(url.c_str(), method, nullptr);
    if (!connection)
        return response;
    if (net_http_connection_iterate(connection) && net_http_connection_done(connection))
    {
        const std::string request_headers =
            account.authorization + "Accept-Encoding: identity\r\n" + headers;
        net_http_connection_set_headers(connection, request_headers.c_str());
        response.reset(net_http_new(connection));
    }
    net_http_connection_free(connection);
    if (!response)
        return response;
    net_http_bound_response(response.get(), limit);
    retro_time_t last_activity = cpu_features_get_time_usec();
    size_t previous = 0, progress = 0;
    while (!net_http_update(response.get(), &progress, nullptr))
    {
        if (progress != previous)
        {
            previous = progress;
            last_activity = cpu_features_get_time_usec();
        }
        if (cpu_features_get_time_usec() - last_activity >= idle_timeout)
        {
            response.reset();
            break;
        }
        usleep(2000);
    }
    return response;
}

const rxml_node_t *child(const rxml_node_t *parent, const char *name)
{
    for (auto *node = parent ? parent->children : nullptr; node; node = node->next)
    {
        const char *colon = std::strrchr(node->name, ':');
        if (std::strcmp(colon ? colon + 1 : node->name, name) == 0)
            return node;
    }
    return nullptr;
}

void list_entries(const rxml_node_t *root, const std::string &path, Directory &directory)
{
    for (auto *entry = root ? root->children : nullptr; entry; entry = entry->next)
    {
        const auto *href = child(entry, "href");
        if (!href || !href->data || !begins(href->data, path))
            continue;
        std::string_view name(href->data + path.size());
        if (!name.empty() && name.back() == '/')
            name.remove_suffix(1);
        const auto *property = child(child(entry, "propstat"), "prop");
        const bool is_directory = child(child(property, "resourcetype"), "collection") != nullptr;
        std::string decoded = decode(name);
        if (!decoded.empty())
            directory.entries.push_back({std::move(decoded), is_directory});
    }
}

const char *header(http_t *response, const char *name)
{
    const char *value = net_http_response_header(response, name);
    return value ? value : "";
}

bool valid_redirect(std::string_view location)
{
    return begins(location, download_path) && location.find_first_of("\r\n\\# \t") == location.npos;
}

bool write_all(int file, const uint8_t *data, size_t size)
{
    while (size)
    {
        const ssize_t written = write(file, data, size);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return false;
        data += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

bool download(const Account &account, std::string path, int output)
{
    uint64_t offset = 0, total = 0;
    std::string validator;
    unsigned redirects = 0;
    do
    {
        const uint64_t end = offset + transfer_window - 1;
        std::string headers =
            "Range: bytes=" + std::to_string(offset) + "-" + std::to_string(end) + "\r\n";
        if (!validator.empty())
            headers += "If-Range: " + validator + "\r\n";
        auto response = request(account, path, "GET", headers, transfer_window);
        const int status = net_http_status(response.get());
        if (status == 307 && redirects++ == 0)
        {
            const std::string_view location(header(response.get(), "Location"));
            if (!valid_redirect(location))
                return false;
            path.assign(location);
            continue;
        }

        size_t size = 0;
        const uint8_t *data = net_http_data(response.get(), &size, false);
        if (!data || !size)
        {
            RARCH_WARN("[RomM] Download failed (HTTP %d).\n", status);
            return false;
        }
        if (status == 200)
            return offset == 0 && write_all(output, data, size);
        if (status != 206)
            return false;

        uint64_t first = 0, last = 0, length = 0;
        int chars = 0;
        const char *range = header(response.get(), "Content-Range");
        if (std::sscanf(range, "bytes %" SCNu64 "-%" SCNu64 "/%" SCNu64 "%n", &first, &last,
                        &length, &chars) != 3 ||
            range[chars] || first != offset || last < first || last > end || last >= length ||
            size != last - first + 1 || (offset && total != length))
            return false;

        if (offset == 0 && last + 1 < length)
        {
            validator = header(response.get(), "ETag");
            if (validator.empty() || begins(validator, "W/"))
                validator = header(response.get(), "Last-Modified");
            if (validator.empty() || validator.find_first_of("\r\n") != validator.npos)
                return false;
        }
        if (!write_all(output, data, size))
            return false;
        offset = last + 1;
        total = length;
    } while (offset < total || offset == 0);
    return true;
}

bool dependent_disc_file(std::string_view name)
{
    const size_t dot = name.rfind('.');
    if (dot == name.npos)
        return false;
    const std::string extension(name.substr(dot));
    for (const char *descriptor : {".cue", ".gdi", ".ccd", ".m3u", ".toc"})
        if (strcasecmp(extension.c_str(), descriptor) == 0)
            return true;
    return false;
}
} // namespace

extern "C" bool ps5_romm_configured(void)
{
    std::string origin;
    return account_origin(origin);
}

extern "C" int ps5_romm_stat(const char *path)
{
    std::string_view platform, file;
    if (!path || !components(path, platform, file))
        return 0;
    return RETRO_VFS_STAT_IS_VALID | (file.empty() ? RETRO_VFS_STAT_IS_DIRECTORY : 0);
}

extern "C" void *ps5_romm_opendir(const char *path)
{
    std::string_view platform, file;
    Account account;
    if (!path || !components(path, platform, file) || !file.empty() || !read_account(account))
        return nullptr;
    const std::string url = collection(platform);
    auto response = request(account, url, "PROPFIND", "Depth: 1\r\n", listing_limit);
    size_t size = 0;
    const auto *data = net_http_data(response.get(), &size, false);
    if (net_http_status(response.get()) != 207 || !data)
    {
        RARCH_WARN("[RomM] Could not list games (HTTP %d).\n", net_http_status(response.get()));
        return nullptr;
    }
    const std::string xml(reinterpret_cast<const char *>(data), size);
    std::unique_ptr<rxml_document_t, decltype(&rxml_free_document)> document(
        rxml_load_document_string(xml.c_str()), rxml_free_document);
    if (!document)
        return nullptr;
    auto directory = std::make_unique<Directory>();
    list_entries(rxml_root_node(document.get()), url, *directory);
    return directory.release();
}

extern "C" bool ps5_romm_readdir(void *opened)
{
    auto &directory = *static_cast<Directory *>(opened);
    if (directory.position >= directory.entries.size())
        return false;
    ++directory.position;
    return true;
}

extern "C" const char *ps5_romm_dirent_name(void *opened)
{
    auto &directory = *static_cast<Directory *>(opened);
    return directory.entries[directory.position - 1].name.c_str();
}

extern "C" bool ps5_romm_dirent_is_dir(void *opened)
{
    auto &directory = *static_cast<Directory *>(opened);
    return directory.entries[directory.position - 1].directory;
}

extern "C" void ps5_romm_closedir(void *opened)
{
    delete static_cast<Directory *>(opened);
}

extern "C" bool ps5_romm_stage(const char *virtual_path, char *local_path, size_t size)
{
    std::string_view platform, name;
    Account account;
    if (!virtual_path || !components(virtual_path, platform, name) || name.empty() ||
        !read_account(account))
        return false;
    if (dependent_disc_file(name))
    {
        RARCH_WARN(
            "[RomM] This disc descriptor needs companion files. Use a self-contained image.\n");
        return false;
    }
    if (mkdir(cache.data(), 0777) != 0 && errno != EEXIST)
        return false;
    const std::string slot =
        std::string(cache) + "/" + std::to_string(cpu_features_get_time_usec());
    const std::string location = slot + "/" + std::string(name);
    if (location.size() >= size || mkdir(slot.c_str(), 0777) != 0)
        return false;
    const std::string partial = slot + "/.download";
    const int output = open(partial.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    bool complete = false;
    if (output >= 0)
    {
        RARCH_LOG("[RomM] Downloading %s.\n", std::string(name).c_str());
        complete = download(account, collection(platform) + encode(name), output);
        complete = close(output) == 0 && complete && rename(partial.c_str(), location.c_str()) == 0;
    }
    if (!complete)
    {
        unlink(partial.c_str());
        rmdir(slot.c_str());
        return false;
    }
    std::memcpy(local_path, location.c_str(), location.size() + 1);
    RARCH_LOG("[RomM] Download complete.\n");
    return true;
}

extern "C" bool ps5_romm_is_cached(const char *path)
{
    return path && begins(path, cache) && path[cache.size()] == '/';
}

extern "C" bool ps5_romm_remove_cached(const char *path)
{
    if (!ps5_romm_is_cached(path))
        return false;
    const std::string_view name(path + cache.size() + 1);
    const size_t slash = name.find('/');
    if (slash == name.npos || !valid_name(name.substr(slash + 1)) ||
        name.substr(0, slash).find_first_not_of("0123456789") != name.npos || slash == 0)
        return false;
    const bool removed = unlink(path) == 0 || errno == ENOENT;
    rmdir(std::string(path, cache.size() + 1 + slash).c_str());
    return removed;
}
