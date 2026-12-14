#ifndef DISPATCH_CXX_H
#define DISPATCH_CXX_H

#include <stdint.h>

class Op {
public:
  virtual uint32_t apply(uint32_t a, uint32_t b) const;
};

class AddOp : public Op {
public:
  uint32_t apply(uint32_t a, uint32_t b) const override;
};

class MulOp : public Op {
public:
  uint32_t apply(uint32_t a, uint32_t b) const override;
};

class XorOp : public Op {
public:
  uint32_t apply(uint32_t a, uint32_t b) const override;
};

class RotOp : public Op {
public:
  uint32_t apply(uint32_t a, uint32_t b) const override;
};

uint32_t run_ops(const Op *const *ops, uint32_t iterations, uint64_t seed);

#endif
