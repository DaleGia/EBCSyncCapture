#include "core.hpp"
#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
namespace py = pybind11;
using namespace ebc;
PYBIND11_MODULE(ebc_native, m) {
  py::class_<Surface>(m, "Surface")
      .def(py::init<int, int, int, Time, int, int>())
      .def(
          "mask",
          [](Surface &s, py::array_t<Time, py::array::c_style> a) {
            if (a.ndim() != 2 || a.shape(1) != 4)
              throw std::invalid_argument("expected int64 columns t,x,y,p");
            py::array_t<bool> mask(a.shape(0));
            auto out = mask.mutable_unchecked<1>();
            auto in = a.unchecked<2>();
            {
              py::gil_scoped_release release;
              for (py::ssize_t i = 0; i < a.shape(0); i++) {
                for (int j = 1; j < 4; j++)
                  if (in(i, j) < 0 || in(i, j) > 65535)
                    throw std::invalid_argument("coordinate");
                out(i) = s.accept(in(i, 0), in(i, 1), in(i, 2), in(i, 3));
              }
            }
            return mask;
          },
          py::arg("events").noconvert());
  py::class_<PID>(m, "PID")
      .def(py::init<double, double, double, double, int, int, int>())
      .def("update", [](PID &pid, double r, double target, double dt, int bias,
                        bool freeze) {
        auto x = pid.update(r, target, dt, bias, freeze);
        py::dict row;
        row["error"] = x.error;
        row["p"] = x.p;
        row["i"] = x.i;
        row["d"] = x.d;
        row["raw"] = x.raw;
        row["requested"] = x.bias;
        row["saturated"] = x.saturated;
        row["frozen"] = x.frozen;
        return row;
      });
}
