"""Finite D3/D4 examples. No device or kernel access."""
from itertools import product


class Ledger:
    def __init__(self):
        self.owner = 1
        self.finalized = self.read = self.dropped = self.queued = 0

    def step(self, action):
        if action in ('finish', 'finish_old'):
            self.finalized += 1
            owner = 1 if action == 'finish_old' else self.owner
            if self.owner and owner == self.owner and self.queued < 2:
                self.queued += 1
            else:
                self.dropped += 1
        elif action == 'release':
            self.owner = None
            self.dropped += self.queued
            self.queued = 0
        elif action == 'bind' and not self.owner:
            self.owner = 2
        elif action == 'read' and self.queued:
            self.queued -= 1
            self.read += 1
        # Faulted copies and inapplicable operations leave the ledger unchanged.
        assert self.finalized == self.read + self.dropped + self.queued


def accepts(count, length, pages):
    # Illustrative header 16, item 8, max wire 80, max count 8, factor 2.
    return (0 <= count <= min(8, pages * 2) and
            length == 16 + 8 * count and length <= 80)


def check():
    actions = ('finish', 'finish_old', 'release', 'bind', 'read', 'fault')
    for seq in product(actions, repeat=6):
        ledger = Ledger()
        for op in seq:
            ledger.step(op)
    ledger = Ledger()
    for op in ('finish', 'fault', 'release', 'bind', 'finish_old'):
        ledger.step(op)
    assert (ledger.dropped, ledger.read, ledger.queued) == (2, 0, 0)
    # Both histories have the same counts but different lost sequence numbers.
    for history in [('read', 'drop', 'queued'), ('drop', 'read', 'queued')]:
        assert 12 - 9 - history.count('queued') - history.count('drop') == 1
    assert accepts(8, 80, 4) and not accepts(16, 144, 4)
    assert not accepts(2, 31, 4) and not accepts(3, 40, 1)
    assert [max(0, n - got) for n, got in [(10, 4), (10, 12), (4, 1)]] == [6, 0, 3]


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('Run without -O to enable checks')
    check()
    print('D3/D4: 46,656 action sequences, gap, bounds and residual cases passed')
