"""Small deterministic cases for D1/D2. Numbers are illustrative."""
from dataclasses import dataclass


@dataclass
class Sync:
    session: int = 1
    epoch: int = 0
    state: str = 'UNBOUND'
    failures: int = 0
    slots: int = 0
    size: int = 0
    base: int = 0
    current: int = 0

    def fail(self):
        self.failures += 1
        self.state = 'DEGRADED' if self.failures >= 3 else 'NEED_RETRY'

    def publish(self, chunks, version):
        if self.state == 'DEGRADED':
            return
        self.epoch += 1
        self.slots = self.size = 0
        if not chunks or len(chunks) > 2 or any(n > 8 or n <= 0 for n in chunks):
            self.state = 'DEGRADED'
            return
        self.slots, self.size = len(chunks), sum(chunks)
        self.base = self.current = version
        self.state = 'SYNCING'

    def delta(self, size):
        if self.state not in ('SYNCING', 'READY'):
            return
        if not 0 < size <= 4 or self.slots >= 3 or self.size + size > 20:
            self.fail()
            return
        self.slots += 1
        self.size += size
        self.current += 1

    def ack(self, session, epoch, base):
        if self.state != 'SYNCING' or (session, epoch, base) != (
                self.session, self.epoch, self.base):
            return False
        self.state = 'READY'
        self.failures = 0
        return True


def check():
    s = Sync()
    s.publish([8, 8], 10)
    s.delta(4)
    assert s.current == 11 and not s.ack(1, 1, 11)
    assert s.ack(1, 1, 10) and not s.ack(1, 1, 10)
    s.publish([8], 11)
    s.delta(4)
    s.delta(4)
    assert s.state == 'SYNCING'  # Two deltas fit after a shorter snapshot.
    assert not s.ack(1, 1, 11) and not s.ack(2, 2, 11)
    for n in range(1, 4):
        s.publish([8, 8], 20)
        s.delta(4)
        s.delta(4)
        assert s.failures == n and not s.ack(1, s.epoch, 20)
    assert s.state == 'DEGRADED'
    old = s.epoch
    s.publish([8], 30)
    assert s.epoch == old
    for chunks in ([9], [8, 8, 1]):
        s = Sync()
        s.publish(chunks, 30)
        assert s.state == 'DEGRADED' and s.slots == 0


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('Run without -O to enable checks')
    check()
    print('D1/D2: publication, capacity, ACK identity and retry cases passed')
