"""An open (outflow) x1 boundary must not carry old side ghosts into the interior.

The stage fills the x1 outflow ghosts of the whole block, its side ghost
columns included, before the exchange brings in the neighbour's cells
(MeshBlockImpl::stage_boundaries). A side ghost cell then still holds what the
stage left there: the saturation adjustment changes owned cells only, and the
chemistry may do the same. The exchange fills the side ghosts, but the outflow
ghosts above or below them have to be formed again from the new values, as the
other walls' are (MeshBlockImpl::exchange_ghost_zones), or the next stage reads
the old ones.

The reduced Jupiter chemistry case of test_sk4_chemistry_source in two blocks
side by side, once as a two-block Mesh and once with one block per process (two
Gloo ranks, MeshBlock.forward as examples/run_hydro.cpp steps it). Two runs
differ only in the side ghosts at the end of every step: a stage forcing scales
them in the last stage, before the saturation adjustment and the chemistry. The
owned cells must be equal bitwise after every step, with an open top and with an
open bottom.

Controls: with reflecting walls the same change is harmless, and the same change
of one owned cell is not, so the forcing does reach the state.

  python test_outflow_side_ghosts.py [--device cuda] [--steps 3] [--face top|bottom]
"""

import argparse
import os
import socket
import sys
import tempfile
from pathlib import Path
from typing import Dict

import torch
import torch.distributed as dist
import torch.multiprocessing as mp
import yaml

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_sk4_chemistry_source import config  # noqa: E402
from test_sk4_mesh_chemistry import fill  # noqa: E402

import kintera as kt  # noqa: E402
import snapy  # noqa: E402
from snapy import Mesh, MeshBlock, MeshBlockOptions, MeshOptions  # noqa: E402

NGHOST = 3
DT = 0.1
FACES = {"top": "x1-outer", "bottom": "x1-inner"}


class _Scale(torch.nn.Module):
    """Scales the side ghosts of hydro_u (or one owned cell) in the last stage; no tendency."""

    def __init__(self, ng: int, factor: float, owned: bool):
        super().__init__()
        self.ng = ng
        self.factor = factor
        self.owned = owned

    def forward(self, variables: Dict[str, torch.Tensor], dt: float, stage: int) -> Dict[str, torch.Tensor]:
        u = variables["hydro_u"]
        ng = self.ng
        if stage == 2:
            if self.owned:
                u[:, ng, ng, u.size(3) // 2] *= self.factor
            else:
                u[:, :ng] *= self.factor
                u[:, -ng:] *= self.factor
                u[:, ng:-ng, :ng] *= self.factor
                u[:, ng:-ng, -ng:] *= self.factor
        return {"hydro_du": torch.zeros_like(u)}


def write_case(directory, face):
    cfg = config("float64")
    cfg["geometry"]["cells"]["nx2"] = 8  # two slabs of four cells, wider than the ghost zone
    cfg["distribute"]["nb2"] = 2
    cfg["dynamics"].update({"anomaly": False, "perturbation-flux": False})
    if face:
        cfg["boundary-condition"]["external"][FACES[face]] = "outflow"
    path = Path(directory) / "case.yaml"
    path.write_text(yaml.safe_dump(cfg))
    forcings = {}
    for name, factor, owned in (("ghosts", 1.5, False), ("owned", 1.5, True)):
        forcings[name] = str(Path(directory) / (name + ".pt"))
        torch.jit.script(_Scale(NGHOST, factor, owned)).save(forcings[name])
    return str(path), forcings


def owned_cells(u):
    return u[:, NGHOST:-NGHOST, NGHOST:-NGHOST, NGHOST:-NGHOST].cpu().clone()


def run_mesh(path, device, steps, forcing):
    """the owned hydro_u of both blocks after every step of a two-block Mesh"""
    options = MeshOptions.from_yaml(path)
    options.blocks_per_process(2)
    mesh = Mesh(options)
    for b in mesh.blocks:
        b.to(device)
    mesh.set_chemistry(kt.KineticsOptions.from_yaml(path))
    if forcing:
        mesh.set_user_stage_forcings([forcing])
    mv, _ = mesh.initialize([fill(b) for b in mesh.blocks])
    out = []
    for _ in range(steps):
        for stage in range(3):
            mesh.forward(mv, DT, stage)
        assert mesh.check_redo(mv) == 0
        out.append(torch.stack([owned_cells(v["hydro_u"]) for v in mv]))
    return out


def run_block(path, steps, forcing):
    """the same for this process's own block, stepped as examples/run_hydro.cpp does"""
    block = MeshBlock(MeshBlockOptions.from_yaml(path))
    block.set_chemistry(kt.KineticsOptions.from_yaml(path))
    if forcing:
        block.set_user_stage_forcings([forcing])
    bv, _ = block.initialize(fill(block))
    out = []
    for _ in range(steps):
        for stage in range(3):
            block.forward(bv, DT, stage)
        assert block.check_redo(bv) == 0
        out.append(owned_cells(bv["hydro_u"]))
    return out


def rank_main(rank, directory, path, steps, forcings):
    os.environ.update(RANK=str(rank), WORLD_SIZE="2", LOCAL_RANK=str(rank),
                      MASTER_ADDR="127.0.0.1", MASTER_PORT="29500", BACKEND="gloo", DEVICE="cpu")
    for _, interface in socket.if_nameindex():
        if interface in ("lo", "lo0"):
            os.environ.setdefault("GLOO_SOCKET_IFNAME", interface)
            break
    torch.set_num_threads(1)
    # a FileStore isolates each run, as in test_eb_distributed
    dist.init_process_group("gloo", init_method=(Path(directory) / "store").as_uri(), rank=rank, world_size=2)
    snapy.distributed.set_process_group(dist.group.WORLD)
    try:
        torch.save([run_block(path, steps, f) for f in forcings], Path(directory) / f"rank-{rank}.pt")
    finally:
        dist.destroy_process_group()


def run_ranks(path, steps, forcings):
    """per forcing, the owned cells of both ranks after every step"""
    with tempfile.TemporaryDirectory() as tmp:
        mp.spawn(rank_main, args=(tmp, path, steps, forcings), nprocs=2, join=True)
        a, b = (torch.load(Path(tmp) / f"rank-{r}.pt") for r in range(2))
    return [[torch.stack(pair) for pair in zip(x, y)] for x, y in zip(a, b)]


def differs(clean, changed):
    """(first step, cells, largest difference over the row's maximum) or None"""
    for step, (a, b) in enumerate(zip(clean, changed)):
        assert torch.isfinite(a).all() and torch.isfinite(b).all()
        d = (a - b).abs()
        if d.any():
            scale = a.abs().amax((0, 2, 3, 4)).clamp_min(1e-300)
            return step + 1, int((d > 0).sum()), (d.amax((0, 2, 3, 4)) / scale).max().item()
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--device", default="cpu")
    ap.add_argument("--steps", type=int, default=3)
    ap.add_argument("--face", choices=sorted(FACES))
    args = ap.parse_args()
    if args.device == "cuda" and not torch.cuda.is_available():
        print("CUDA is not available; skipping")
        return 0
    device = torch.device(args.device)
    torch.set_num_threads(1)
    failures = []
    for face in [args.face] if args.face else ["top", "bottom", None]:
        name = "open " + face if face else "reflecting walls"
        with tempfile.TemporaryDirectory() as tmp:
            path, forcings = write_case(tmp, face)
            order = [None, forcings["ghosts"], forcings["owned"]]
            arms = {"two-block Mesh": [run_mesh(path, device, args.steps, f) for f in order]}
            if args.device == "cpu":  # Gloo exchanges CPU tensors only
                arms["one block per process"] = run_ranks(path, args.steps, order)
        for arm, (clean, ghosts, owned) in arms.items():
            d = differs(clean, ghosts)
            print("%s, %s: owned cells %s" % (name, arm, "do not depend on the side ghosts" if d is None else
                  "DEPEND on the side ghosts from step %d (%d values, up to %.1e of the maximum)" % d))
            if d is not None:
                failures.append("%s, %s" % (name, arm))
            if differs(clean, owned) is None:
                failures.append("%s, %s: control failed, a changed owned cell makes no difference" % (name, arm))
    for f in failures:
        print("FAIL:", f)
    print("PASSED" if not failures else "FAILED (%d)" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
