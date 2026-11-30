import os
from unittest import mock

from pase import config

from helpers import PaseTest


class ConfigTest(PaseTest):
    def test_defaults_match_ollama_setup(self):
        with mock.patch.dict(os.environ, {
            "PASE_LLM_MODEL": "",
            "PASE_LLM_BASE_URL": "",
            "PASE_LLM_API_KEY": "",
            "PASE_MAX_DIGEST_CHARS": "",
            "PASE_NO_LLM": "",
        }):
            cfg = config.load_config(self.tmp / "none.toml")
        self.assertEqual(cfg.llm_base_url, "http://127.0.0.1:11434/v1")
        self.assertEqual(cfg.llm_model, "gemma3:1b")
        self.assertEqual(cfg.llm_api_key, "ollama")
        self.assertEqual(cfg.llm_timeout, 60)
        self.assertEqual(cfg.max_digest_chars, 6000)
        self.assertFalse(cfg.no_llm)
        self.assertEqual(cfg.watch_interval, 120)

    def test_toml_shape_and_env_override(self):
        path = self.tmp / "config.toml"
        path.write_text(
            "[llm]\n"
            'base_url = "http://example:1234/v1"\n'
            'model = "file-model"\n'
            'api_key = "file-key"\n'
            "timeout = 7\n"
            "max_digest_chars = 1234\n"
            "enabled = false\n"
            "[sync]\n"
            "watch_interval = 9\n"
            "[inbox]\n"
            "hide_working = false\n"
        )
        with mock.patch.dict(os.environ, {
            "PASE_LLM_MODEL": "",
            "PASE_LLM_BASE_URL": "",
            "PASE_LLM_API_KEY": "",
            "PASE_LLM_TIMEOUT": "",
            "PASE_MAX_DIGEST_CHARS": "",
            "PASE_NO_LLM": "",
        }):
            cfg = config.load_config(path)
        self.assertEqual(cfg.llm_model, "file-model")
        self.assertEqual(cfg.llm_base_url, "http://example:1234/v1")
        self.assertEqual(cfg.llm_timeout, 7.0)
        self.assertEqual(cfg.max_digest_chars, 1234)
        self.assertTrue(cfg.no_llm)
        self.assertEqual(cfg.watch_interval, 9)
        self.assertFalse(cfg.hide_working)

        with mock.patch.dict(os.environ, {
            "PASE_LLM_MODEL": "env-model",
            "PASE_MAX_DIGEST_CHARS": "4321",
            "PASE_NO_LLM": "0",
        }):
            cfg = config.load_config(path)
        self.assertEqual(cfg.llm_model, "env-model")
        self.assertEqual(cfg.max_digest_chars, 4321)
        self.assertFalse(cfg.no_llm)

    def test_missing_and_broken_config_is_ignored(self):
        broken = self.tmp / "broken.toml"
        broken.write_text("this is not toml ===")
        cfg = config.load_config(broken)
        self.assertEqual(cfg.llm_model, "test-model")  # env from the test harness

    def test_db_env_override(self):
        cfg = config.load_config(self.tmp / "none.toml")
        self.assertEqual(str(cfg.db_path), os.environ["PASE_DB"])

    def test_wrong_typed_values_raise_config_error(self):
        cases = [
            '[llm]\ntimeout = "abc"\n',
            '[sync]\nwatch_interval = "soon"\n',
            '[llm]\nmax_digest_chars = "lots"\n',
            '[llm]\nmax_attempts = "many"\n',
            'llm = "not-a-table"\n',
        ]
        for index, text in enumerate(cases):
            path = self.tmp / f"bad-{index}.toml"
            path.write_text(text)
            with self.assertRaises(config.ConfigError):
                config.load_config(path)
