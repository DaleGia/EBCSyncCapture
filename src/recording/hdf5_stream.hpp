#pragma once
#include <array>
#include <cstdint>
#include <stdexcept>
#include <vector>
#ifdef EBC_RUNTIME_310
// Debian serial HDF5 1.14 runtime-only fallback. Prefer vendor headers when
// installed.
extern "C" {
using hid_t = int64_t;
using hsize_t = unsigned long long;
int H5open();
int H5Zfilter_avail(int);
int H5Zget_filter_info(int, unsigned *);
extern hid_t H5T_NATIVE_LLONG_g, H5T_NATIVE_USHORT_g, H5T_NATIVE_DOUBLE_g;
hid_t H5Fcreate(const char *, unsigned, hid_t, hid_t);
int H5Fclose(hid_t);
int H5Fflush(hid_t, int);
hid_t H5Gcreate2(hid_t, const char *, hid_t, hid_t, hid_t);
int H5Gclose(hid_t);
hid_t H5Tarray_create2(hid_t, unsigned, const hsize_t *);
int H5Tclose(hid_t);
hid_t H5PTcreate_fl(hid_t, const char *, hid_t, hsize_t, int);
int H5PTappend(hid_t, size_t, const void *);
int H5PTclose(hid_t);
int H5LTset_attribute_string(hid_t, const char *, const char *, const char *);
}
constexpr unsigned H5F_ACC_EXCL = 4;
constexpr int H5F_SCOPE_GLOBAL = 1;
constexpr hid_t H5P_DEFAULT = 0;
#define H5T_NATIVE_LLONG H5T_NATIVE_LLONG_g
#define H5T_NATIVE_USHORT H5T_NATIVE_USHORT_g
#define H5T_NATIVE_DOUBLE H5T_NATIVE_DOUBLE_g
constexpr int H5Z_FILTER_DEFLATE = 1;
constexpr unsigned H5Z_FILTER_CONFIG_ENCODE_ENABLED = 1;
#else
#include <hdf5.h>
#include <hdf5_hl.h>
#endif
namespace ebc::recording::hdf5 {
template <class T> T checked(T n) {
  if (n < 0)
    throw std::runtime_error("HDF5 failure");
  return n;
}
struct File {
  hid_t id;
  explicit File(const char *path) {
    checked(H5open());
    id = checked(H5Fcreate(path, H5F_ACC_EXCL, 0, 0));
  }
  void attr(const char *key, const char *value) {
    checked(H5LTset_attribute_string(id, "/", key, value));
  }
  void attr(const char *path, const char *key, const char *value) {
    checked(H5LTset_attribute_string(id, path, key, value));
  }
  void close() {
    if (id >= 0) {
      auto r = H5Fclose(id);
      id = -1;
      checked(r);
    }
  }
  ~File() {
    if (id >= 0)
      H5Fclose(id);
  }
};
struct Group {
  hid_t id;
  Group(File &f, const char *path) {
    id = checked(H5Gcreate2(f.id, path, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
  }
  void close() {
    if (id >= 0) {
      auto r = H5Gclose(id);
      id = -1;
      checked(r);
    }
  }
  ~Group() {
    if (id >= 0)
      H5Gclose(id);
  }
};
template <typename T, size_t N> class Table {
  hid_t id;

public:
  using Row = std::array<T, N>;
  Table(File &f, const char *name, hid_t type, int chunk,
        int compression = -1) {
    hsize_t n = N;
    auto array = checked(H5Tarray_create2(type, 1, &n));
    id = H5PTcreate_fl(f.id, name, array, chunk, compression);
    checked(H5Tclose(array));
    checked(id);
  }
  void append(const Row *data, size_t n) {
    if (n)
      checked(H5PTappend(id, n, data));
  }
  void add(const Row &r) { append(&r, 1); }
  void close() {
    auto r = H5PTclose(id);
    id = -1;
    checked(r);
  }
  ~Table() {
    if (id >= 0)
      H5PTclose(id);
  }
};
} // namespace ebc::recording::hdf5
