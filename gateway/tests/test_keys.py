import random
import unittest

from ledger_gateway import keys


class KeysTest(unittest.TestCase):
    def test_intent_keys_are_stable_across_processes(self):
        # Pinned: a key that changed between runs would make every retry after a restart pay again.
        self.assertEqual(keys.intent_key("task-1", "item-1", 0), (0xEBC8AE8743940807, 0x00DEB6370FDBDC7E))

    def test_one_line_item_one_key_however_the_call_is_phrased(self):
        self.assertEqual(keys.intent_key("t", "i", 0), keys.intent_key("t", "i", 0))
        self.assertNotEqual(keys.intent_key("t", "i", 0), keys.intent_key("t", "i", 1))  # a human-approved retry
        self.assertNotEqual(keys.intent_key("t", "i", 0), keys.intent_key("t", "j", 0))

    def test_fields_are_length_prefixed(self):
        self.assertNotEqual(keys.intent_key("ab", "c", 0), keys.intent_key("a", "bc", 0))
        self.assertNotEqual(keys.call_key("t", "ab", 1, "c"), keys.call_key("t", "a", 1, "bc"))

    def test_the_original_spec_key_changes_when_a_retry_is_rephrased(self):
        self.assertNotEqual(keys.call_key("t", "Acme", 500, "Invoice 42"), keys.call_key("t", "Acme", 500, "invoice #42"))

    def test_random_keys_are_never_zero(self):
        rng = random.Random(1)
        self.assertTrue(all(keys.random_key(rng) != (0, 0) for _ in range(1000)))


if __name__ == "__main__":
    unittest.main()
