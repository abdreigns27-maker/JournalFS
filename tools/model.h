// A trivial in-memory model of the file system, used for differential testing: every
// random operation is applied to the real file system and to this model, and the results
// (success / failure and the final tree) must agree.
#pragma once

#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "common.h"

namespace tools {

struct Node {
  bool dir = false;
  std::string data;
  std::map<std::string, Node> kids;
};

inline std::string hex32s(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "%08x", v);
  return buf;
}

class Model {
 public:
  Model() {
    root.dir = true;
    root.kids["lost+found"].dir = true;
  }
  Node root;

  static std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> c;
    std::string cur;
    for (size_t i = 0; i <= p.size(); ++i) {
      if (i == p.size() || p[i] == '/') {
        if (!cur.empty()) c.push_back(cur);
        cur.clear();
      } else {
        cur += p[i];
      }
    }
    return c;
  }
  static bool namesOk(const std::vector<std::string>& c) {
    for (auto& s : c)
      if (s.size() > NAME_MAX_LEN) return false;
    return true;
  }
  Node* find(const std::vector<std::string>& c, size_t n) {
    Node* cur = &root;
    for (size_t i = 0; i < n; ++i) {
      if (!cur->dir) return nullptr;
      auto it = cur->kids.find(c[i]);
      if (it == cur->kids.end()) return nullptr;
      cur = &it->second;
    }
    return cur;
  }
  // parent directory of the last component, or nullptr
  Node* parentOf(const std::vector<std::string>& c) {
    if (c.empty()) return nullptr;
    Node* p = find(c, c.size() - 1);
    return (p && p->dir) ? p : nullptr;
  }

  bool mkdir(const std::string& path) {
    auto c = split(path);
    if (!namesOk(c)) return false;
    Node* p = parentOf(c);
    if (!p || p->kids.count(c.back())) return false;
    p->kids[c.back()].dir = true;
    return true;
  }
  bool writeFile(const std::string& path, const std::string& data) {
    auto c = split(path);
    if (!namesOk(c) || data.size() > MAX_FILE_SIZE) return false;
    Node* p = parentOf(c);
    if (!p) return false;
    auto it = p->kids.find(c.back());
    if (it != p->kids.end() && it->second.dir) return false;
    Node& n = p->kids[c.back()];
    n.dir = false;
    n.data = data;
    return true;
  }
  bool appendFile(const std::string& path, const std::string& data) {
    auto c = split(path);
    if (!namesOk(c)) return false;
    Node* p = parentOf(c);
    if (!p) return false;
    auto it = p->kids.find(c.back());
    if (it == p->kids.end()) return writeFile(path, data);
    if (it->second.dir) return false;
    if (it->second.data.size() + data.size() > MAX_FILE_SIZE) return false;
    it->second.data += data;
    return true;
  }
  bool removeFile(const std::string& path) {
    auto c = split(path);
    if (!namesOk(c)) return false;
    Node* p = parentOf(c);
    if (!p) return false;
    auto it = p->kids.find(c.back());
    if (it == p->kids.end() || it->second.dir) return false;
    p->kids.erase(it);
    return true;
  }
  bool rmdir(const std::string& path) {
    auto c = split(path);
    if (!namesOk(c)) return false;
    Node* p = parentOf(c);
    if (!p) return false;
    auto it = p->kids.find(c.back());
    if (it == p->kids.end() || !it->second.dir || !it->second.kids.empty()) return false;
    p->kids.erase(it);
    return true;
  }
  bool rename(const std::string& from, const std::string& to) {
    auto cf = split(from), ct = split(to);
    if (!namesOk(cf) || !namesOk(ct) || cf.empty() || ct.empty()) return false;
    Node* pf = parentOf(cf);
    if (!pf || !pf->kids.count(cf.back())) return false;
    Node* pt = parentOf(ct);
    if (!pt || pt->kids.count(ct.back())) return false;
    if (ct.size() > cf.size() && std::equal(cf.begin(), cf.end(), ct.begin())) return false;
    Node moved = std::move(pf->kids[cf.back()]);
    pf->kids.erase(cf.back());
    // the destination parent pointer may have been invalidated by the erase: look it up again
    pt = parentOf(ct);
    pt->kids[ct.back()] = std::move(moved);
    return true;
  }

  static void dump(const Node& n, const std::string& path, std::string& out) {
    for (const auto& kv : n.kids) {
      std::string p = path + "/" + kv.first;
      if (kv.second.dir) {
        out += p + "/ dir\n";
        dump(kv.second, p, out);
      } else {
        const std::string& d = kv.second.data;
        out += p + " file " + std::to_string(d.size()) + " " +
               hex32s(crc32(reinterpret_cast<const uint8_t*>(d.data()), d.size())) + "\n";
      }
    }
  }
  std::string digest() const {
    std::string out;
    dump(root, "", out);
    return out;
  }
  void paths(const Node& n, const std::string& path, std::vector<std::pair<std::string, bool>>& out) const {
    for (const auto& kv : n.kids) {
      std::string p = path + "/" + kv.first;
      out.emplace_back(p, kv.second.dir);
      if (kv.second.dir) paths(kv.second, p, out);
    }
  }
};

// ------------------------------------------------------------- random operations
enum class OpKind { Mkdir, Write, Append, Remove, Rmdir, Rename };

struct Planned {
  OpKind kind = OpKind::Mkdir;
  std::string path, path2;
  std::string data;
  std::string describe() const {
    static const char* n[] = {"mkdir", "write", "append", "remove", "rmdir", "rename"};
    std::string s = std::string(n[static_cast<int>(kind)]) + " " + path;
    if (kind == OpKind::Rename) s += " -> " + path2;
    if (kind == OpKind::Write || kind == OpKind::Append) s += " (" + std::to_string(data.size()) + " B)";
    return s;
  }
};

inline Planned planOp(const Model& m, Rng& rng, int maxBlocks) {
  static const char* pool[] = {"a", "b", "c", "d", "e"};
  std::vector<std::pair<std::string, bool>> all;
  m.paths(m.root, "", all);
  std::vector<std::string> dirs = {""};
  for (auto& p : all)
    if (p.second) dirs.push_back(p.first);
  auto randomPath = [&]() {
    int mode = static_cast<int>(rng.below(10));
    if (mode < 5) {  // new child of an existing directory
      std::string d = dirs[rng.below(dirs.size())];
      return d + "/" + pool[rng.below(5)];
    }
    if (mode < 8 && !all.empty()) return all[rng.below(all.size())].first;  // an existing path
    std::string p;                                                           // a random path (often invalid)
    int depth = 1 + static_cast<int>(rng.below(3));
    for (int i = 0; i < depth; ++i) p += std::string("/") + pool[rng.below(5)];
    if (rng.chance(2)) p += "/" + std::string(NAME_MAX_LEN + 1, 'x');  // too-long name
    return p;
  };
  static const size_t sizes[] = {0, 1, 7, 100, 4095, 4096, 4097, 9000, 17000, 50000, 70000};
  Planned p;
  int r = static_cast<int>(rng.below(100));
  if (r < 14) p.kind = OpKind::Mkdir;
  else if (r < 42) p.kind = OpKind::Write;
  else if (r < 62) p.kind = OpKind::Append;
  else if (r < 78) p.kind = OpKind::Remove;
  else if (r < 86) p.kind = OpKind::Rmdir;
  else p.kind = OpKind::Rename;
  p.path = randomPath();
  if (p.kind == OpKind::Rename) p.path2 = randomPath();
  if (p.kind == OpKind::Write || p.kind == OpKind::Append) {
    size_t n = sizes[rng.below(sizeof(sizes) / sizeof(sizes[0]))];
    if (static_cast<int>(n / 4096) > maxBlocks) n = 4096;
    p.data = generateData(n, rng.next());
  }
  return p;
}

inline bool modelApply(Model& m, const Planned& p) {
  switch (p.kind) {
    case OpKind::Mkdir: return m.mkdir(p.path);
    case OpKind::Write: return m.writeFile(p.path, p.data);
    case OpKind::Append: return m.appendFile(p.path, p.data);
    case OpKind::Remove: return m.removeFile(p.path);
    case OpKind::Rmdir: return m.rmdir(p.path);
    case OpKind::Rename: return m.rename(p.path, p.path2);
  }
  return false;
}

inline void fsApply(FileSystem& fs, const Planned& p, const std::string& prefix) {
  switch (p.kind) {
    case OpKind::Mkdir: fs.mkdir(prefix + p.path); break;
    case OpKind::Write: fs.writeFile(prefix + p.path, p.data); break;
    case OpKind::Append: fs.appendFile(prefix + p.path, p.data); break;
    case OpKind::Remove: fs.removeFile(prefix + p.path); break;
    case OpKind::Rmdir: fs.rmdir(prefix + p.path); break;
    case OpKind::Rename: fs.rename(prefix + p.path, prefix + p.path2); break;
  }
}

// Errors that are legitimate "the disk is full" conditions rather than semantic errors.
inline bool isResourceError(const std::string& msg) {
  return msg.find("no space") != std::string::npos || msg.find("no free inodes") != std::string::npos ||
         msg.find("directory is full") != std::string::npos;
}

}  // namespace tools
