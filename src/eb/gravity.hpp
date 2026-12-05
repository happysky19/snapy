#pragma once

#include <torch/types.h>

#include <array>
#include <memory>

#include "topography.hpp"

namespace snap {
class MeshBlockImpl;

// Dry hydrostatic reference, sampled at fluid-volume and open-face centroids:
// isothermal at Tref, or the T(z) of dynamics/eb-reference-temperature.
// sigma = p / pref and rho_sigma = rho * rt / pref of the reference; they
// coincide when it is isothermal.
// E denotes gas energy; the conservative transport variable is E + rho*phi.
struct EBGravity {
  explicit EBGravity(MeshBlockImpl const& block);
  torch::Tensor normalized(torch::Tensor const& w,
                           MeshBlockImpl const& b) const;
  void restore(torch::Tensor lr, int d) const;
  void add(torch::Tensor du, torch::Tensor const& rho,
           const std::array<torch::Tensor, 3>& flux, double dt) const;

  double g, pref, rt;
  std::shared_ptr<HeightGraphPressure> topography;
  std::shared_ptr<HeightGraphVelocity> terrain_velocity;
  torch::Tensor sigma, rho_sigma, rho0, energy0, phi, wall_sigma,
      wall_rho_sigma, force0;
  std::array<torch::Tensor, 3> face_sigma, face_rho_sigma, work_low, work_high;
};
}  // namespace snap
