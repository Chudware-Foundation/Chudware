// vtu_writer.cpp — see sim/vtu_writer.h.
#include "sim/vtu_writer.h"

#include <miniz.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

namespace chudware::sim {
namespace {

// Chudware mid-edge order {0,1},{1,2},{2,0},{3,0},{3,2},{3,1} mapped onto VTK's
// VTK_QUADRATIC_TETRA order {0,1},{1,2},{2,0},{0,3},{1,3},{2,3}: only the last
// two mid-edge nodes differ, so 8 and 9 swap. The permutation is its own inverse.
constexpr int kTet10ToVtk[10] = {0, 1, 2, 3, 4, 5, 6, 7, 9, 8};

// VTK's own default block size for compressed arrays.
constexpr std::size_t kBlockBytes = 32768;

void append_int(std::string &out, long long value) {
  char buf[24];
  const int n = std::snprintf(buf, sizeof(buf), "%lld", value);
  if (n > 0) out.append(buf, static_cast<size_t>(n));
}

template <typename T> void put(std::vector<uint8_t> &raw, T value) {
  uint8_t bytes[sizeof(T)];
  std::memcpy(bytes, &value, sizeof(T));
  raw.insert(raw.end(), bytes, bytes + sizeof(T));
}

// One array in VTK's compressed layout: UInt64 header {blocks, block size, last
// block size, compressed size of each block}, then the zlib streams.
bool append_compressed(std::string &appended, const std::vector<uint8_t> &raw,
                       std::string &error) {
  const std::size_t blocks = raw.empty() ? 0 : (raw.size() + kBlockBytes - 1) / kBlockBytes;
  const std::size_t last = raw.empty() ? 0 : raw.size() - (blocks - 1) * kBlockBytes;
  std::vector<uint64_t> header{blocks, kBlockBytes, last};
  std::string streams;
  std::vector<unsigned char> buffer(mz_compressBound(static_cast<mz_ulong>(kBlockBytes)));
  for (std::size_t b = 0; b < blocks; ++b) {
    const std::size_t size = b + 1 == blocks ? last : kBlockBytes;
    mz_ulong packed = static_cast<mz_ulong>(buffer.size());
    if (mz_compress2(buffer.data(), &packed, raw.data() + b * kBlockBytes,
                     static_cast<mz_ulong>(size), 6) != MZ_OK) {
      error = "vtu: zlib compression failed";
      return false;
    }
    header.push_back(packed);
    streams.append(reinterpret_cast<const char *>(buffer.data()), packed);
  }
  appended.append(reinterpret_cast<const char *>(header.data()),
                  header.size() * sizeof(uint64_t));
  appended += streams;
  return true;
}

// Values as Float32 or Float64. A non-finite value is written as zero, as the
// ASCII writer did: ParaView's filters reject nan/inf.
std::vector<uint8_t> real_bytes(const std::vector<double> &values, bool float64) {
  std::vector<uint8_t> raw;
  raw.reserve(values.size() * (float64 ? 8 : 4));
  for (double v : values) {
    const double finite = std::isfinite(v) ? v : 0.0;
    if (float64) put(raw, finite);
    else put(raw, static_cast<float>(finite));
  }
  return raw;
}

// The XML attribute `name="..."` inside `tag`, or empty.
std::string attribute(const std::string &tag, const std::string &name) {
  const std::string key = " " + name + "=\"";
  const std::size_t at = tag.find(key);
  if (at == std::string::npos) return {};
  const std::size_t from = at + key.size();
  const std::size_t to = tag.find('"', from);
  return to == std::string::npos ? std::string() : tag.substr(from, to - from);
}

bool decompress(const std::string &data, std::size_t offset, std::vector<uint8_t> &raw,
                std::string &error) {
  auto read_u64 = [&](std::size_t at, uint64_t &v) {
    if (at + 8 > data.size()) return false;
    std::memcpy(&v, data.data() + at, 8);
    return true;
  };
  uint64_t blocks = 0, block = 0, last = 0;
  if (!read_u64(offset, blocks) || !read_u64(offset + 8, block) ||
      !read_u64(offset + 16, last) || blocks > (uint64_t(1) << 32) ||
      block > (uint64_t(1) << 31) || last > block) {
    error = "vtu: truncated or malformed compressed array header";
    return false;
  }
  std::size_t at = offset + 24 + blocks * 8;
  raw.clear();
  for (uint64_t b = 0; b < blocks; ++b) {
    uint64_t packed = 0;
    if (!read_u64(offset + 24 + b * 8, packed) || at + packed > data.size()) {
      error = "vtu: compressed block runs past the end of the file";
      return false;
    }
    const uint64_t size = b + 1 == blocks ? last : block;
    const std::size_t start = raw.size();
    raw.resize(start + size);
    mz_ulong out = static_cast<mz_ulong>(size);
    if (mz_uncompress(raw.data() + start, &out,
                      reinterpret_cast<const unsigned char *>(data.data() + at),
                      static_cast<mz_ulong>(packed)) != MZ_OK ||
        out != size) {
      error = "vtu: zlib block does not decompress to its declared size";
      return false;
    }
    at += packed;
  }
  return true;
}

template <typename T> std::vector<T> as(const std::vector<uint8_t> &raw) {
  std::vector<T> values(raw.size() / sizeof(T));
  if (!values.empty()) std::memcpy(values.data(), raw.data(), values.size() * sizeof(T));
  return values;
}

bool reals(const std::string &type, const std::vector<uint8_t> &raw,
           std::vector<double> &out) {
  if (type == "Float64") {
    out = as<double>(raw);
    return true;
  }
  if (type == "Float32") {
    const auto f = as<float>(raw);
    out.assign(f.begin(), f.end());
    return true;
  }
  return false;
}

} // namespace

bool write_vtu(const std::string &path, const std::vector<double> &points,
               const std::vector<int> &tets, int nodes_per_elem,
               const std::vector<VtuPointField> &fields, std::string &error,
               const std::vector<uint16_t> &material_id, bool float64) {
  error.clear();
  if (path.empty()) {
    error = "vtu: empty output path";
    return false;
  }
  if (nodes_per_elem != 4 && nodes_per_elem != 10) {
    error = "vtu: only tet4 and tet10 meshes can be written (nodes_per_elem=" +
            std::to_string(nodes_per_elem) + ")";
    return false;
  }
  if (points.empty() || points.size() % 3 != 0) {
    error = "vtu: points must be a non-empty n*3 array";
    return false;
  }
  const size_t stride = static_cast<size_t>(nodes_per_elem);
  if (tets.empty() || tets.size() % stride != 0) {
    error = "vtu: connectivity length is not a multiple of nodes_per_elem";
    return false;
  }
  const size_t n_nodes = points.size() / 3;
  const size_t n_cells = tets.size() / stride;
  if (!material_id.empty() && material_id.size() != n_cells) {
    error = "vtu: material_id length must match the cell count";
    return false;
  }
  for (int index : tets) {
    if (index < 0 || static_cast<size_t>(index) >= n_nodes) {
      error = "vtu: connectivity references a node outside the mesh";
      return false;
    }
  }
  for (const VtuPointField &field : fields) {
    if (field.name.empty() || field.name.find_first_of("\"<>&") != std::string::npos) {
      error = "vtu: point field requires a plain name";
      return false;
    }
    if (field.components != 1 && field.components != 3) {
      error = "vtu: point field '" + field.name +
              "' must have 1 or 3 components";
      return false;
    }
    if (field.values.size() !=
        n_nodes * static_cast<size_t>(field.components)) {
      error = "vtu: point field '" + field.name + "' has " +
              std::to_string(field.values.size()) + " values, expected " +
              std::to_string(n_nodes * static_cast<size_t>(field.components));
      return false;
    }
  }

  try {
    const auto out_path = std::filesystem::u8path(path);
    if (out_path.has_parent_path() && !out_path.parent_path().empty()) {
      std::error_code ec;
      std::filesystem::create_directories(out_path.parent_path(), ec);
      if (ec && !std::filesystem::is_directory(out_path.parent_path())) {
        error = "vtu: cannot create directory for '" + path + "': " + ec.message();
        return false;
      }
    }

    const char *real = float64 ? "Float64" : "Float32";
    std::string xml, appended;
    // Each array is described in the XML; its bytes go to the appended block at the
    // offset the description names.
    auto array = [&](const std::string &type, const std::string &name, int components,
                     const std::vector<uint8_t> &raw) {
      xml += "        <DataArray type=\"" + type + "\"";
      if (!name.empty()) xml += " Name=\"" + name + "\"";
      if (components > 1) {
        xml += " NumberOfComponents=\"";
        append_int(xml, components);
        xml += "\"";
      }
      xml += " format=\"appended\" offset=\"";
      append_int(xml, static_cast<long long>(appended.size()));
      xml += "\"/>\n";
      return append_compressed(appended, raw, error);
    };

    // Name the first scalar/vector field as the Piece's active array so a
    // viewer colours by something meaningful on open.
    std::string active_scalar, active_vector;
    for (const VtuPointField &field : fields) {
      if (field.components == 3 && active_vector.empty())
        active_vector = field.name;
      if (field.components == 1 && active_scalar.empty())
        active_scalar = field.name;
    }

    xml += "<?xml version=\"1.0\"?>\n";
    xml += "<VTKFile type=\"UnstructuredGrid\" version=\"1.0\" "
           "byte_order=\"LittleEndian\" header_type=\"UInt64\" "
           "compressor=\"vtkZLibDataCompressor\">\n";
    xml += "  <UnstructuredGrid>\n";
    xml += "    <Piece NumberOfPoints=\"";
    append_int(xml, static_cast<long long>(n_nodes));
    xml += "\" NumberOfCells=\"";
    append_int(xml, static_cast<long long>(n_cells));
    xml += "\">\n";

    xml += "      <PointData";
    if (!active_scalar.empty()) xml += " Scalars=\"" + active_scalar + "\"";
    if (!active_vector.empty()) xml += " Vectors=\"" + active_vector + "\"";
    xml += ">\n";
    for (const VtuPointField &field : fields)
      if (!array(real, field.name, field.components, real_bytes(field.values, float64)))
        return false;
    xml += "      </PointData>\n";
    if (!material_id.empty()) {
      xml += "      <CellData Scalars=\"material_id\">\n";
      std::vector<uint8_t> raw;
      raw.reserve(material_id.size() * 2);
      for (uint16_t id : material_id) put(raw, id);
      if (!array("UInt16", "material_id", 1, raw)) return false;
      xml += "      </CellData>\n";
    }

    xml += "      <Points>\n";
    if (!array(real, "", 3, real_bytes(points, float64))) return false;
    xml += "      </Points>\n      <Cells>\n";
    {
      std::vector<uint8_t> raw;
      raw.reserve(tets.size() * 4);
      for (size_t e = 0; e < n_cells; ++e) {
        const int *element = &tets[e * stride];
        for (size_t j = 0; j < stride; ++j)
          put(raw, static_cast<int32_t>(nodes_per_elem == 10 ? element[kTet10ToVtk[j]]
                                                             : element[j]));
      }
      if (!array("Int32", "connectivity", 1, raw)) return false;
      raw.clear();
      for (size_t e = 1; e <= n_cells; ++e) put(raw, static_cast<int64_t>(e * stride));
      if (!array("Int64", "offsets", 1, raw)) return false;
      raw.assign(n_cells, static_cast<uint8_t>(nodes_per_elem == 10 ? 24 : 10));
      if (!array("UInt8", "types", 1, raw)) return false;
    }
    xml += "      </Cells>\n";
    xml += "    </Piece>\n  </UnstructuredGrid>\n";
    xml += "  <AppendedData encoding=\"raw\">\n   _";

    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "vtu: cannot open '" + path + "' for writing";
      return false;
    }
    out.write(xml.data(), static_cast<std::streamsize>(xml.size()));
    out.write(appended.data(), static_cast<std::streamsize>(appended.size()));
    static const char kTail[] = "\n  </AppendedData>\n</VTKFile>\n";
    out.write(kTail, sizeof(kTail) - 1);
    out.flush();
    if (!out) {
      error = "vtu: write to '" + path + "' failed";
      return false;
    }
    return true;
  } catch (const std::exception &e) {
    error = std::string("vtu: ") + e.what();
    return false;
  } catch (...) {
    error = "vtu: unknown failure";
    return false;
  }
}

bool read_vtu(const std::string &path, VtuContents &out, std::string &error) {
  error.clear();
  out = VtuContents{};
  try {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) {
      error = "vtu: cannot open '" + path + "'";
      return false;
    }
    const std::string file((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const std::size_t marker = file.find("<AppendedData encoding=\"raw\">");
    const std::size_t underscore =
        marker == std::string::npos ? marker : file.find('_', marker);
    const std::size_t root = file.find("<VTKFile");
    const std::size_t root_end = root == std::string::npos ? root : file.find('>', root);
    if (underscore == std::string::npos || root_end == std::string::npos ||
        attribute(file.substr(root, root_end - root), "header_type") != "UInt64" ||
        attribute(file.substr(root, root_end - root), "compressor") !=
            "vtkZLibDataCompressor") {
      error = "vtu: not the appended zlib layout write_vtu produces";
      return false;
    }
    const std::string data = file.substr(underscore + 1);
    const std::string xml = file.substr(0, marker);
    std::vector<int32_t> connectivity;
    std::vector<int64_t> offsets;
    std::vector<uint8_t> types;
    enum class Section { None, PointData, CellData, Points, Cells } section = Section::None;
    for (std::size_t at = xml.find('<'); at != std::string::npos; at = xml.find('<', at + 1)) {
      const std::size_t end = xml.find('>', at);
      if (end == std::string::npos) break;
      const std::string tag = xml.substr(at, end - at + 1);
      if (tag.rfind("<PointData", 0) == 0) section = Section::PointData;
      else if (tag.rfind("<CellData", 0) == 0) section = Section::CellData;
      else if (tag.rfind("<Points", 0) == 0) section = Section::Points;
      else if (tag.rfind("<Cells", 0) == 0) section = Section::Cells;
      else if (tag.rfind("</", 0) == 0) section = Section::None;
      if (tag.rfind("<DataArray", 0) != 0) continue;
      if (attribute(tag, "format") != "appended") {
        error = "vtu: array is not appended data";
        return false;
      }
      std::vector<uint8_t> raw;
      if (!decompress(data, std::stoull(attribute(tag, "offset")), raw, error)) return false;
      const std::string type = attribute(tag, "type"), name = attribute(tag, "Name");
      const std::string components = attribute(tag, "NumberOfComponents");
      bool known = true;
      if (section == Section::Points) {
        known = reals(type, raw, out.points);
      } else if (section == Section::PointData) {
        VtuPointField field;
        field.name = name;
        field.components = components.empty() ? 1 : std::stoi(components);
        known = reals(type, raw, field.values);
        out.fields.push_back(std::move(field));
      } else if (section == Section::CellData && name == "material_id" && type == "UInt16") {
        out.material_id = as<uint16_t>(raw);
      } else if (section == Section::Cells) {
        if (name == "connectivity" && type == "Int32") connectivity = as<int32_t>(raw);
        else if (name == "offsets" && type == "Int64") offsets = as<int64_t>(raw);
        else if (name == "types" && type == "UInt8") types = raw;
        else known = false;
      }
      if (!known) {
        error = "vtu: unexpected array '" + name + "' of type " + type;
        return false;
      }
    }
    if (out.points.empty() || offsets.empty() || types.empty()) {
      error = "vtu: points or cells are missing";
      return false;
    }
    const int cell = types.front();
    out.nodes_per_elem = cell == 24 ? 10 : cell == 10 ? 4 : 0;
    const std::size_t stride = static_cast<std::size_t>(out.nodes_per_elem);
    if (!stride || std::any_of(types.begin(), types.end(), [&](uint8_t t) { return t != cell; }) ||
        connectivity.size() != offsets.size() * stride ||
        offsets.back() != static_cast<int64_t>(connectivity.size())) {
      error = "vtu: cells are not one tetrahedron family";
      return false;
    }
    out.tets.resize(connectivity.size());
    for (std::size_t e = 0; e < offsets.size(); ++e)
      for (std::size_t j = 0; j < stride; ++j)
        out.tets[e * stride + static_cast<std::size_t>(stride == 10 ? kTet10ToVtk[j]
                                                                   : static_cast<int>(j))] =
            connectivity[e * stride + j];
    return true;
  } catch (const std::exception &e) {
    error = std::string("vtu: ") + e.what();
    return false;
  }
}

} // namespace chudware::sim
