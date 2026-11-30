from pase import preprocess

from helpers import PaseTest


class PreprocessTest(PaseTest):
    def events(self):
        return [
            {"kind": "user", "text": "Please fix the login bug \x1b[31mnow\x1b[0m"},
            {"kind": "assistant", "text": "I inspected the module."},
            {"kind": "tool", "text": "Edit: src/auth.py"},
            {"kind": "tool", "text": "Bash: pytest -q"},
        ]

    def test_digest_contains_useful_context_and_strips_ansi(self):
        digest = preprocess.build_digest(self.events())
        self.assertIn("[user] Please fix the login bug now", digest)
        self.assertIn("[assistant] I inspected the module.", digest)
        self.assertIn("[tool] Edit: src/auth.py", digest)
        self.assertNotIn("\x1b", digest)

    def test_digest_is_bounded(self):
        events = [
            {"kind": "user", "text": "first " + "a" * 5000},
            {"kind": "assistant", "text": "b" * 5000},
            {"kind": "tool", "text": "Read: x"},
        ]
        for limit in (300, 1000, 6000):
            digest = preprocess.build_digest(events, max_chars=limit)
            self.assertLessEqual(len(digest), limit)
        self.assertIn("first", preprocess.build_digest(events, max_chars=1000))

    def test_repeated_text_is_dropped(self):
        repeated = "The same long assistant boilerplate sentence repeated here."
        events = [
            {"kind": "assistant", "text": repeated},
            {"kind": "assistant", "text": repeated},
        ]
        digest = preprocess.build_digest(events)
        self.assertEqual(digest.count("The same long assistant"), 1)

    def test_first_and_latest_prompt(self):
        events = [
            {"kind": "assistant", "text": "hello"},
            {"kind": "user", "text": "first request"},
            {"kind": "user", "text": "latest request"},
        ]
        self.assertEqual(preprocess.first_user_prompt(events), "first request")
        self.assertEqual(preprocess.latest_user_prompt(events), "latest request")
        self.assertEqual(preprocess.latest_assistant_text(events), "hello")

    def test_empty_digest(self):
        self.assertIn("no transcript", preprocess.build_digest([]))

    def test_osc_and_control_characters_are_stripped(self):
        from pase.readers.base import clean_text

        raw = "\x1b]0;window title\x07Fix the \x00bug\x07\x1b[31m now\x1b[0m!"
        self.assertEqual(clean_text(raw, 100), "Fix the bug now!")
        # ST-terminated OSC is also removed.
        self.assertEqual(clean_text("a\x1b]8;;http://x\x1b\\b", 100), "ab")
