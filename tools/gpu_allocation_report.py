"""Reconstruct live native allocation requirements and explicit guest VA overlap at a WDDM sample."""
import argparse
import csv
from collections import Counter, defaultdict
from dataclasses import dataclass
from itertools import groupby
from pathlib import Path


@dataclass
class Allocation:
    address: int
    source: str
    storage: str
    heap: int
    dimension: int
    flags: int
    guest_flags: int
    required: int
    owned: int
    guest: int
    span: int
    cpu_reservation: int
    wrapper_released: bool = False

    @classmethod
    def read(cls, row):
        return cls(int(row["object"], 16), row["source"], row["storage"], int(row["heap_type"]),
                   int(row["dimension"]), int(row["flags"]), int(row.get("guest_flags", -1)),
                   int(row["required_bytes"]), int(row["owned_bytes"]), int(row["guest_va"], 16),
                   int(row["guest_bytes"]), int(row["cpu_reservation_base"], 16))

    def category(self):
        heap = {0: "unknown", 1: "DEFAULT", 2: "UPLOAD", 3: "READBACK",
                4: "CUSTOM", 5: "GPU_UPLOAD"}.get(self.heap, str(self.heap))
        flags = self.guest_flags if self.guest_flags >= 0 else self.flags
        if not self.dimension:
            role = "heap"
        elif self.dimension == 1:
            role = "buffer"
        else:
            role = {2: "1D", 3: "2D", 4: "3D"}.get(self.dimension, "texture")
        roles = [name for bit, name in ((1, "RT"), (2, "DS"), (4, "UAV")) if flags & bit]
        if roles:
            basis = "guest" if self.guest_flags >= 0 else "native"
            role += "." + basis + "-" + "+".join(roles)
        return f"{self.source} {heap} {role}"


def events(path):
    with path.open(encoding="ascii", newline="") as stream:
        for row in csv.DictReader(stream):
            # The controlled launcher can terminate during the last buffered write.
            if None not in row.values():
                yield int(row["qpc_ns"]), row


def read_identity(path):
    for _, row in events(path):
        if row["event"] == "create":
            return int(row["pid"]), row["adapter_luid"]
    raise ValueError("The trace contains no native allocations")


def peak_backing(path, adapter):
    live = {}
    total = peak = point = 0
    for tick, row in events(path):
        address = row["object"]
        if row["event"] == "create" and row["adapter_luid"] == adapter:
            amount = int(row["owned_bytes"])
            live[address] = amount
            total += amount
            if total > peak:
                peak, point = total, tick
        elif row["event"] == "destroy":
            total -= live.pop(address, 0)
    return point


def reconstruct(path, adapter, point):
    live = {}
    barriers = Counter()
    last = 0
    for tick, row in events(path):
        if tick > point:
            break
        event = row["event"]
        address = int(row["object"], 16)
        if event == "create" and row["adapter_luid"] == adapter:
            live[address] = Allocation.read(row)
        elif event == "destroy":
            live.pop(address, None)
        elif event == "guest-release" and address in live:
            live[address].wrapper_released = True
        elif event == "alias-barrier":
            other = int(row["other"], 16)
            if address in live or other in live:
                a, b = live.get(address), live.get(other)
                if a and b and a.guest and b.guest:
                    overlap = max(a.guest, b.guest) < min(a.guest + a.span, b.guest + b.span)
                    barriers["overlapping explicit guest VAs" if overlap else "disjoint explicit guest VAs"] += 1
                else:
                    barriers["one or both guest extents unknown"] += 1
            elif not address and not other:
                barriers["unspecified resources (adapter unknown)"] += 1
        last = tick
    else:
        return list(live.values()), barriers, last, point > last
    return list(live.values()), barriers, last, False


def select_budget(path, pid, adapter, requested):
    if not path:
        return None
    best = None
    with path.open(encoding="utf-8-sig", newline="") as stream:
        for row in csv.DictReader(stream):
            if int(row["pid"]) != pid or row["adapter_luid"] != adapter:
                continue
            tick, usage = int(row["qpc_ns"]), int(row["local_usage"])
            score = -abs(tick - requested) if requested is not None else usage
            if best is None or score > best[0]:
                best = score, row
    if not best:
        raise ValueError(f"No WDDM sample for PID {pid}, adapter {adapter}")
    return best[1]


def coverage(allocations):
    endpoints = Counter()
    extent_sum = 0
    for obj in allocations:
        if obj.span:
            endpoints[obj.guest] += 1
            endpoints[obj.guest + obj.span] -= 1
            extent_sum += obj.span
    union = multiple = depth = last = 0
    for end, delta in sorted(endpoints.items()):
        if depth:
            union += end - last
        if depth > 1:
            multiple += end - last
        depth += delta
        last = end
    return extent_sum, union, multiple


def print_groups(allocations):
    groups = defaultdict(lambda: [0, 0, 0])
    informational = defaultdict(lambda: [0, 0])
    for obj in allocations:
        if obj.storage in ("heap", "committed"):
            group = groups[obj.category()]
            group[0] += 1
            group[1] += obj.owned
            if obj.wrapper_released:
                group[2] += obj.owned
        else:
            group = informational[(obj.storage, obj.category())]
            group[0] += 1
            group[1] += obj.required
    print("Live owning heaps and committed resources in bytes")
    print("objects\towned_bytes\tguest_released_subset_bytes\tcategory")
    for key, (count, owned, retired) in sorted(groups.items(), key=lambda entry: -entry[1][1]):
        print(f"{count}\t{owned}\t{retired}\t{key}")
    print(f"tracked_backing_bytes={sum(group[1] for group in groups.values())}")
    unknown = sum(a.storage == "committed" and not a.required for a in allocations)
    if unknown:
        print(f"additional_committed_resources_with_unknown_requirement={unknown}")
    if informational:
        print("Additional resource requirements, excluded from tracked_backing_bytes")
        print("objects\trequired_bytes\tstorage\tcategory")
        for (storage, key), (count, size) in sorted(informational.items()):
            print(f"{count}\t{size}\t{storage}\t{key}")


def print_aliases(allocations, limit):
    placed = [a for a in allocations if a.guest and a.source == "guest.placed_x" and not a.wrapper_released]
    for label, rows in (("buffer_widths", [a for a in placed if a.dimension == 1]),
                        ("with_texture_guest_allocation_requirements", placed)):
        summed, union, multiple = coverage(rows)
        print(f"{label} objects={len(rows)} summed_guest_bytes={summed} union_bytes={union} "
              f"multiply_covered_address_bytes={multiple} excess_multiplicity_bytes={summed - union} "
              f"unknown_extents={sum(not a.span for a in rows)}")
    duplicates = [list(members) for _, members in groupby(sorted(placed, key=lambda a: a.guest), key=lambda a: a.guest)]
    duplicates = [members for members in duplicates if len(members) > 1]
    print(f"simultaneously_live_duplicate_guest_bases={len(duplicates)}")
    for members in sorted(duplicates, key=lambda group: -sum(a.owned for a in group))[:limit]:
        print(f"  guest_va=0x{members[0].guest:x} objects={len(members)} native_owned_bytes={sum(a.owned for a in members)} "
              f"cpu_reservation_base=0x{members[0].cpu_reservation:x}")
    cache = [a for a in allocations if a.source in ("texture_cache.committed", "texture_cache.placed")]
    cache_ranges = [a for a in cache if a.guest and a.span]
    guest_textures = [a for a in placed if a.dimension > 1 and a.span]
    common_bases = {a.guest for a in guest_textures} & {a.guest for a in cache_ranges}
    cache_union = coverage(cache_ranges)[1]
    guest_union = coverage(guest_textures)[1]
    intersection = cache_union + guest_union - coverage(cache_ranges + guest_textures)[1]
    print(f"cache_textures_with_known_guest_extent={len(cache_ranges)}/{len(cache)} "
          f"guest_and_cache_common_bases={len(common_bases)} "
          f"known_guest_and_cache_address_intersection_bytes={intersection}")
    print("Address overlap measures logical GFX10 ranges. Reclaimable native bytes require "
          "compatible layouts, preserved contents and synchronized resource use.")


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("trace", type=Path, help="CSV produced by XSX_GPU_ALLOCATIONS_FILE")
    args.add_argument("--budget", type=Path, help="same-process GPU budget CSV from gpu_memory_trace.py")
    args.add_argument("--at-qpc-ns", type=int, help="snapshot timestamp (default: peak local WDDM or peak tracked backing)")
    args.add_argument("--adapter", help="adapter LUID, e.g. 00000000_00014ffd (default: first traced adapter)")
    args.add_argument("--largest", type=int, default=8, help="number of exact-base groups to display")
    opts = args.parse_args()
    pid, first_adapter = read_identity(opts.trace)
    adapter = opts.adapter or first_adapter
    sample = select_budget(opts.budget, pid, adapter, opts.at_qpc_ns)
    point = opts.at_qpc_ns
    if point is None:
        point = int(sample["qpc_ns"]) if sample else peak_backing(opts.trace, adapter)
    live, barriers, last_event, past_end = reconstruct(opts.trace, adapter, point)
    print(f"pid={pid} adapter={adapter} qpc_ns={point} last_recorded_event_ns={last_event}")
    if past_end:
        print(f"Requested time is {(point - last_event) / 1e6:.1f} ms beyond the last complete trace row. "
              "Resource categories below reflect the last recorded state.")
    if sample:
        print(f"WDDM wall_local={sample['wall_local']} sample_qpc_ns={sample['qpc_ns']} local_usage={sample['local_usage']} "
              f"local_budget={sample['local_budget']} nonlocal_usage={sample['nonlocal_usage']} "
              f"sample_delta_ms={(int(sample['qpc_ns']) - point) / 1e6:.1f}")
    print_groups(live)
    print_aliases(live, max(0, opts.largest))
    for kind, count in sorted(barriers.items()):
        print(f"recorded_guest_alias_barriers={count} {kind}")


if __name__ == "__main__":
    main()
