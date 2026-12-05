#include "gravity.hpp"

#include <algorithm>
#include <cmath>
#include <kintera/thermo/thermo.hpp>
#include <snap/mesh/meshblock.hpp>
#include <tuple>
#include <utility>
#include <vector>

namespace snap {
using torch::Tensor;

namespace {
// Integral of dz / T over dz where T = temp + lapse * dz.
double layer(double dz, double temp, double lapse) {
  return lapse != 0. ? std::log1p(lapse * dz / temp) / lapse : dz / temp;
}

// T linear in z between the nodes and constant beyond them. Layer s starts
// at base[s]; layers 0 and n extend the end nodes. start[s] integrates dz / T
// from z0 to base[s], so ln(p / p(z0)) = g / R * (start + layer) is exactly
// hydrostatic.
struct TemperatureProfile {
  TemperatureProfile(std::vector<double> const& z, std::vector<double> const& t,
                     double z0)
      : node(z), base(z), temp(t) {
    if (z.empty()) return;
    base.insert(base.begin(), z[0]);
    temp.insert(temp.begin(), t[0]);
    lapse.assign(base.size(), 0.);
    start.assign(base.size(), 0.);
    for (size_t s = 1; s < z.size(); ++s)
      lapse[s] = (t[s] - t[s - 1]) / (z[s] - z[s - 1]);
    for (size_t s = 2; s < base.size(); ++s)
      start[s] = start[s - 1] +
                 layer(base[s] - base[s - 1], temp[s - 1], lapse[s - 1]);
    size_t s = std::lower_bound(z.begin(), z.end(), z0) - z.begin();
    double offset = start[s] + layer(z0 - base[s], temp[s], lapse[s]);
    for (auto& v : start) v -= offset;
  }

  // The integral of dz / T from z0 to z, and T at z.
  std::pair<Tensor, Tensor> operator()(Tensor const& z) const {
    auto s = torch::searchsorted(torch::tensor(node, z.options()), z);
    auto at = [&](std::vector<double> const& v) {
      return torch::tensor(v, z.options()).take(s);
    };
    auto dz = z - at(base), t0 = at(temp), gamma = at(lapse);
    auto tilted = gamma != 0.;
    auto integral = torch::where(
        tilted, (gamma * dz / t0).log1p() / torch::where(tilted, gamma, 1.),
        dz / t0);
    return {at(start) + integral, t0 + gamma * dz};
  }

  std::vector<double> node, base, temp, lapse, start;
};
}  // namespace

EBGravity::EBGravity(MeshBlockImpl const& b) {
  const auto& eb = *b.eb_geometry();
  auto c = b.pcoord;
  auto eos = b.phydro->peos;
  auto th = eos->options->thermo();
  auto const& op = b.phydro->options;
  g = op->grav()->grav1();
  rt = eos->gas_constant_dry() * th->Tref();
  pref = th->Pref();
  if (eb.height.defined())
    topography = std::make_shared<HeightGraphPressure>(b);
  if (op->level_set_velocity() &&
      c->options->x1min() == c->options->global_x1min())
    terrain_velocity = std::make_shared<HeightGraphVelocity>(b);
  double z0 = c->options->global_x1min();
  // Any hydrostatic p and rho known at every centroid keep rest exact. The
  // reconstruction sees rho / rho_sigma and p / sigma, constants for the
  // reference; one scale for both would need T = Tref everywhere.
  TemperatureProfile profile(op->eb_reference_height(),
                             op->eb_reference_temperature(), z0);
  auto scales = [&](Tensor const& z) -> std::pair<Tensor, Tensor> {
    if (profile.node.empty()) {
      auto s = (g * (z - z0) / rt).exp();
      return {s, s};
    }
    auto [integral, temp] = profile(z);
    auto s = (g / eos->gas_constant_dry() * integral).exp();
    return {s, s * th->Tref() / temp};
  };
  phi = -g * (eb.cell_centroid[0] - z0);
  std::tie(sigma, rho_sigma) = scales(eb.cell_centroid[0]);
  rho0 = (pref / rt) * rho_sigma;
  energy0 = (pref / (eos->options->gammad() - 1.)) * sigma;
  std::tie(wall_sigma, wall_rho_sigma) = scales(eb.wall_centroid[0]);
  auto volume = c->cell_volume().reshape_as(phi);
  auto inv =
      torch::where(volume > 0., 1. / torch::where(volume > 0., volume, 1.), 0.);
  // The discrete surface integral of reference pressure must cancel the
  // corresponding Riemann and wall fluxes, including on inclined cut cells.
  force0 = pref * wall_sigma * eb.wall_area_vector;
  std::array<Tensor, 3> areas{c->face_area1(), c->face_area2(),
                              c->face_area3()};
  for (int d = 0; d < 3; ++d) {
    int ax = 2 - d, n = phi.size(ax);
    auto pf = -g * (eb.face_centroid[d][0] - z0);
    auto [scale, rho_scale] = scales(eb.face_centroid[d][0]);
    face_sigma[d] = scale.narrow(ax, 0, n);
    face_rho_sigma[d] = rho_scale.narrow(ax, 0, n);
    if (n == 1) continue;
    auto lo = areas[d].narrow(ax, 0, n), hi = areas[d].narrow(ax, 1, n);
    force0[d].add_(pref * (hi * scale.narrow(ax, 1, n) - lo * face_sigma[d]));
    // A shared mass flux carries potential energy at the open-face centroid.
    // Subtracting phi_cell times its mass tendency gives the gas-energy work.
    work_low[d] = inv * lo * (phi - pf.narrow(ax, 0, n));
    work_high[d] = inv * hi * (phi - pf.narrow(ax, 1, n));
  }
  force0.mul_(inv);
}

Tensor EBGravity::normalized(Tensor const& w, MeshBlockImpl const& b) const {
  auto q = w.clone();
  for (int row : {IDN, IPR}) {
    q[row].div_(row == IDN ? rho_sigma : sigma);
    // Reflect the normalized thermodynamic state even when the ghost and
    // interior cut-cell centroids have different heights.
    int ng = b.pcoord->options->nghost();
    const auto& boundaries = b.options->bfuncs();
    for (size_t face = 0; face < std::min<size_t>(6, boundaries.size());
         ++face) {
      int axis = 2 - static_cast<int>(face / 2);
      int n = sigma.size(axis);
      if (n == 1 || !is_reflecting(boundaries[face])) continue;
      bool upper = face % 2;
      q[row]
          .narrow(axis, upper ? n - ng : 0, ng)
          .copy_(q[row].narrow(axis, upper ? n - 2 * ng : ng, ng).flip({axis}));
    }
  }
  return q;
}

void EBGravity::restore(Tensor lr, int d) const {
  lr.select(1, IDN).mul_(face_rho_sigma[d]);
  lr.select(1, IPR).mul_(face_sigma[d]);
}

void EBGravity::add(Tensor du, Tensor const& rho,
                    const std::array<Tensor, 3>& flux, double dt) const {
  du.narrow(0, IVX, 3).add_(dt * force0);
  du[IVX].add_(dt * g * (rho - rho0));
  for (int d = 0; d < 3; ++d) {
    if (!flux[d].defined() || !work_low[d].defined()) continue;
    auto mass = flux[d][IDN];
    du[IPR].add_(dt *
                 (work_high[d] * mass.roll(-1, 2 - d) - work_low[d] * mass));
  }
}

}  // namespace snap
