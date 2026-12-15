"""Synthetic-only parser tests."""
import unittest
from check_inline import declarations, instructions, correlate, DEBUG


class TestInline(unittest.TestCase):
    def test_lexical(self):
        sample = """#ifdef CONFIG_NUMA
static int node_reclaim(int i) {
    /* upager_native(x, 9, 9, UPCTX_DIRECT); */
    upager_native(x, 7, 2, UPCTX_UNKNOWN);
}
#else
int node_reclaim(int i) {
}
#endif"""
        a, b, c = declarations(sample, {"node_reclaim"})
        self.assertEqual(a["guards"], [("ifdef", ["CONFIG_NUMA"])])
        self.assertEqual(c["guards"], [("else", ["CONFIG_NUMA"])])
        self.assertEqual((b["name"], b["action"]), ("node_reclaim", 2))

    def test_sections(self):
        sample = "[ 1] .debug_info PROGBITS\n[12] .BTF.ext PROGBITS\n[ 3] __jump_table PROGBITS"
        self.assertEqual(DEBUG.findall(sample), [".debug_info", ".BTF.ext", "__jump_table"])

    def test_target(self):
        obj = "  10: mov $0x7,%esi\n  12: mov $0x2,%edx\n  14: call 19 <me+0x9> 15: R_X86_64_PLT32 upager_native-0x4"
        elf = "  20: mov $0x7,%esi\n  22: mov $0x2,%edx\n  24: call 90 <upager_native>"
        def probe(linked, addrs):
            return list(correlate(instructions(obj, 16, 16, False), list(instructions(linked, 32, 16, True)),
                                  {"upager_native": addrs}, {"upager_native"}))[0]
        self.assertEqual(probe(elf, [(144, 1)])["immediate_hint"], {"si": 7, "dx": 2})
        self.assertFalse(probe(elf, [(144, 1), (145, 1)])["linked"])
        self.assertFalse(probe(elf, [(145, 1)])["linked"])
        self.assertFalse(probe(elf.replace("24:", "25:"), [(144, 1)])["linked"])
        self.assertEqual(probe(elf.replace("0x2", "0x1"), [(144, 1)])["immediate_hint"], {})

    def test_barrier_and_indirect(self):
        s = "  10: mov $0x7,%esi\n  12: jne a\n  14: call 18 <upager_native>\n  19: call *%rax"
        result = list(instructions(s, 16, 16, True))
        self.assertEqual(len(result), 1)
        self.assertEqual(result[0]["constants"], {})


if __name__ == "__main__":
    unittest.main()
