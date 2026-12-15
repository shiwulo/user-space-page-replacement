import unittest

from check_inventory import base, branches, data_refs, lexical
from inventory_scope import scope
from inventory_link import linked_sites, text_index


class IndexTests(unittest.TestCase):
    def test_tokens(self):
        text = '/* run_cmd()\n */ memory_high_write(x); // kswapd\n"x lru_gen_aaa"; &kswapd;'
        self.assertEqual(list(lexical(text)), [("memory_high_write", 2, "paren"), ("kswapd", 3, "token")])

    def test_clones(self):
        self.assertEqual(base("shrink_node.constprop.1.cold"), "shrink_node")
        self.assertEqual(base("shrink_node.old"), "shrink_node.old")

    def test_relocation_over_placeholder(self):
        text = ("Disassembly of section .text:\n00001 <memory_high_write>:\n"
                "  a: call b <memory_high_write+0x2>\tb: R_X86_64_PLT32\ttry_to_free_mem_cgroup_pages-0x4\n"
                "  b: jmp d <memory_high_write+0x4>\n  c: call *%rax\n"
                "  d: call e <memory_high_write+0x5>\te: R_X86_64_PLT32\t__x86_indirect_thunk_rax-0x4")
        self.assertEqual([e[4:] for e in branches(text)], [
            ("try_to_free_mem_cgroup_pages", "relocation"), (None, "indirect"), (None, "indirect-thunk")])

    def test_callback(self):
        table = "0000 l O .rodata 0040 demo\n0020 l F .text 0004 lru_gen_seq_write"
        refs = "RELOCATION RECORDS FOR [.rodata]:\n0008 R_X86_64_64 .text+0x20\n0040 R_X86_64_64 .text+0x20"
        r = list(data_refs(table, refs))
        self.assertEqual(len(r), 1)
        self.assertEqual(r[0][2:4], ([("demo", 8)], ["lru_gen_seq_write"]))

    def test_unrelated_local_name(self):
        records = {"run_cmd": {"symbols": [["elsewhere.o", "run_cmd", "t"]]},
                   "lru_gen_seq_write": {"symbols": [["expected.o", "lru_gen_seq_write", "t"]]}}
        edges = [["expected.o", ".text", "10", "lru_gen_seq_write", "call", "run_cmd", "disassembly"]]
        paths = {"test": [("expected.o", "lru_gen_seq_write", "expected.o", "run_cmd")]}
        x, _ = scope(paths, [], records, edges, [], {}, base)
        self.assertEqual(x["test"][0]["reason"], "missing-target-symbol")

    def test_cross_object(self):
        records = {"memory_high_write": {"symbols": [["a.o", "memory_high_write", "t"]]},
                   "try_to_free_pages": {"symbols": [["a.o", "try_to_free_pages", "U"],
                                                      ["b.o", "try_to_free_pages", "T"]]}}
        paths = {"test": [("a.o", "memory_high_write", "b.o", "try_to_free_pages")]}
        obj = {o: dict(archive_member=True) for o in ("a.o", "b.o", "c.o")}
        edges = [["a.o", ".text", "1", "memory_high_write", "call", "try_to_free_pages", "relocation"]]
        def verdict():
            return scope(paths, [], records, edges, [], obj, base)[0]["test"][0]["reason"]
        self.assertEqual(verdict(), "object-branch")
        records["try_to_free_pages"]["symbols"].append(["c.o", "try_to_free_pages", "T"])
        self.assertEqual(verdict(), "no-direct-branch")


class LinkedTests(unittest.TestCase):
    def test_scope(self):
        symbols = text_index("src t 100 20\ndst T 400 40\n")
        def dump(a, b):
            self.assertEqual((a, b), (0x100, 0x120))
            return """ 100: call 400 <dst>
 110: jmp 400 <dst>
 111: call 401 <dst>
 112: call 400 <alias>
 113: call 400 <dst+0x1>
 120: call 400 <dst>
"""
        self.assertEqual(linked_sites(symbols, "src", "dst", "call", dump), [0])
        self.assertEqual(linked_sites(symbols, "src", "dst", "jmp", dump), [16])

    def test_ambiguous_and_absent(self):
        for extra in ("", "dst t 400", "dst t 400 10\ndst t 500 20"):
            symbols = text_index("src T 100 10\n" + extra)
            self.assertEqual(linked_sites(symbols, "src", "dst", "call", self.fail), [])


if __name__ == "__main__":
    unittest.main()
