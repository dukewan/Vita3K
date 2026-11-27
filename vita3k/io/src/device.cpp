// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <fstream>
#include <map>
#include <mutex>
#include <algorithm>
#include <cctype>

#include <io/device.h>

namespace device {

std::string construct_normalized_path(const VitaIoDevice dev, const std::string &path, const std::string &ext) {
    const auto device_path = get_device_string(dev, true);
    if (path.empty()) { // Wants the device only
        auto ret = device_path + "/";
        return ret;
    }

    // Normalize the path
    auto normalized = path;
    normalized.front() == '/' ? normalized = device_path + normalized : normalized = device_path + '/' + normalized;

    if (!ext.empty()) {
        if (fs::path(normalized).has_extension()) {
            const auto last_index = normalized.find_last_of('.');
            normalized = normalized.substr(0, last_index + 1) + ext;
        }
        normalized += '.' + ext;
    }

    return normalized;
}

std::string remove_device_from_path(const std::string &path, const VitaIoDevice device, const std::string &mod_path) {
    if (device == VitaIoDevice::_INVALID)
        return {};
    // Trim the path to include only the substring after the device string
    const auto device_length = get_device_string(device, true).length();
    auto out = path;
    out = out.substr(device_length, out.size());
    if (!mod_path.empty())
        !out.empty() && out.front() == '/' ? out = mod_path + out : out = mod_path + '/' + out;
    if (!out.empty() && out.front() == '/')
        out = out.substr(1, out.length());

    return out;
}

VitaIoDevice get_device(const std::string &path) {
    if (path.empty())
        return VitaIoDevice::_INVALID;

    const auto colon = path.find_first_of(':');
    if (colon == std::string::npos)
        return VitaIoDevice::_INVALID;

    auto p = path.substr(0, colon);
    std::ranges::transform(p, p.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    VitaIoDevice result;
    if (boost::describe::enum_from_string(p.c_str(), result))
        return result;
    else
        return VitaIoDevice::_INVALID;
}

std::string get_device_string(const VitaIoDevice dev, const bool with_colon) {
    return with_colon ? std::string(boost::describe::enum_to_string(dev, "")).append(":") : boost::describe::enum_to_string(dev, "");
}

std::string remove_duplicate_device(const std::string &path, VitaIoDevice &device) {
    auto cur_path = remove_device_from_path(path, device);
    if (get_device(cur_path) != VitaIoDevice::_INVALID) {
        device = get_device(cur_path);
        if (cur_path.find_first_of(':') != std::string::npos)
            cur_path = remove_duplicate_device(cur_path, device);
        return cur_path;
    }

    return path;
}

static std::string youdian_source(const fs::path &vita_fs_path, const std::string &title_id) {
    static std::mutex lock;
    static std::map<std::string, std::string> known;
    const std::string key = vita_fs_path.string() + "|" + title_id;
    std::lock_guard<std::mutex> guard(lock);
    if (const auto it = known.find(key); it != known.end())
        return it->second;
    std::string root;
    std::ifstream file((vita_fs_path / "ux0" / "app" / title_id / ".youdian_source").string());
    if (file)
        std::getline(file, root);
    while (!root.empty() && (root.back() == '\r' || root.back() == '\n' || root.back() == '/'))
        root.pop_back();
    known[key] = root;
    return root;
}

fs::path youdian_app_dir(const fs::path &vita_fs_path, const std::string &title_id) {
    const std::string root = youdian_source(vita_fs_path, title_id);
    return root.empty() ? vita_fs_path / "ux0" / "app" / title_id : fs::path(root);
}

fs::path construct_emulated_path(const VitaIoDevice dev, const fs::path &path, const fs::path &base_path, const bool redirect_pwd, const std::string &ext) {
    if (redirect_pwd && dev == VitaIoDevice::host0) {
        return fs::current_path() / path;
    }
    // youdian: ux0:app/<id>/… of a game run where it is (youdian_app_dir) read from its own folder.
    if (dev == VitaIoDevice::ux0) {
        const std::string rel = path.generic_string();
        if (rel.rfind("app/", 0) == 0 && rel.size() >= 13 && (rel.size() == 13 || rel[13] == '/')) {
            const std::string root = youdian_source(base_path, rel.substr(4, 9));
            if (!root.empty()) {
                fs::path out{ root };
                if (rel.size() > 14)
                    out /= rel.substr(14);
                if (!ext.empty())
                    out.replace_extension(ext);
                return out;
            }
        }
    }
    return fs_utils::construct_file_name(base_path, get_device_string(dev, false), path, ext);
}

} // namespace device
