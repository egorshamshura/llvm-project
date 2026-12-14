#ifndef IFACE_H
#define IFACE_H

#include <stdint.h>

class Iface {
public:
  virtual uint32_t apply(uint32_t a, uint32_t b) const = 0;
};

class ScaleOp : public Iface {
public:
  uint32_t apply(uint32_t a, uint32_t b) const override;
};

uint32_t run_iface(const Iface *obj, uint32_t iterations, uint64_t seed);

#endif
