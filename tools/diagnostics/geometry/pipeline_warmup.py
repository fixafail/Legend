"""Follow successful native PSO creation for explicitly requested program families."""
import re


class PipelineWarmup:
    event = re.compile(rb'\[D3D12\] (Declared pipeline|Native state ready) (\S+) variant=(\d+)\b')

    def __init__(self, families):
        self.families = {name.encode('ascii'): set() for name in families}
        self.ready = set()
        self.offset = 0

    def observe(self, path):
        if not path.exists():
            return
        with path.open('rb') as stream:
            stream.seek(self.offset)
            for line in stream:
                if not line.endswith(b'\n'):
                    break
                self.offset += len(line)
                match = self.event.search(line)
                if not match:
                    continue
                kind, name, variant = match.groups()
                key = (name, variant)
                for family, declarations in self.families.items():
                    if family in name:
                        if kind == b'Declared pipeline':
                            declarations.add(key)
                        else:
                            self.ready.add(key)

    def complete(self):
        return all(keys and keys <= self.ready for keys in self.families.values())

    def counts(self):
        keys = set().union(*self.families.values())
        return len(keys & self.ready), len(keys)
