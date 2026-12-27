"""Proof metadata regression tests. No compiler is needed."""
from contextlib import redirect_stdout, redirect_stderr
from io import StringIO
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import proofs
import run


class ProofTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for name in ("smoke", "detail", "unmapped", "other"):
            (self.root / (name + ".cb")).write_text("source", encoding="utf-8")
        self.suite = self.root / "suite.toml"
        self.suite.write_text(
            '[smoke]\nsource = "smoke.cb"\ncompile = true\nproofs = ["first", "second"]\n'
            '[detail]\nsource = "detail.cb"\ncompile = true\nproofs = ["first"]\n'
            '[unmapped]\nsource = "unmapped.cb"\ncompile = true\n'
            '[other]\nsource = "other.cb"\ncompile = true\nproofs = ["third"]\n',
            encoding="utf-8")
        self.catalog = self.root / "proofs.toml"
        self.catalog.write_text(
            '[claims.first]\nanchor = "prov:one"\nguarantee = "first guarantee"\nsmoke = ["smoke"]\n'
            '[claims.second]\nanchor = "prov:one"\nguarantee = "second guarantee"\nsmoke = ["smoke"]\n'
            '[claims.third]\nanchor = "prov:three"\nguarantee = "third guarantee"\nsmoke = ["other"]\n',
            encoding="utf-8")

    def get_claims(self):
        cases = run.load_suites(self.root)
        return cases, proofs.load_claims(self.catalog, cases)

    def test_quick_deduplicates_witnesses_and_excludes_unmapped(self):
        cases, catalog = self.get_claims()
        smoke, missing = proofs.select_quick(cases, catalog)
        self.assertEqual([case[0] for case in smoke], ["smoke", "other"])
        self.assertEqual(missing, {})
        claims, finer = proofs.drill_down(cases, smoke, {"smoke"})
        self.assertEqual(claims, {"first", "second"})
        self.assertEqual([case[0] for case in finer], ["detail"])
        self.assertEqual(proofs.drill_down(cases, smoke, {"other"})[1], [])

    def test_missing_witness_for_filtered_selection_is_reported(self):
        cases, catalog = self.get_claims()
        selected, missing = proofs.select_quick([c for c in cases if c[0] == "detail"], catalog)
        self.assertEqual(selected, [])
        self.assertEqual(missing, {"first": ("smoke",)})

    def test_unmapped_coverage_explicit(self):
        cases, catalog = self.get_claims()
        stdout = StringIO()
        with redirect_stdout(stdout):
            proofs.report(cases, catalog)
        self.assertIn("3/4 conformance tests; 1 unmapped", stdout.getvalue())

    def test_dangling_claim_and_missing_catalog(self):
        cases = run.load_suites(self.root)
        self.catalog.unlink()
        with self.assertRaisesRegex(proofs.ProofError, "missing"):
            proofs.load_claims(self.catalog, cases)
        self.catalog.write_text('[claims.first]\nanchor = "prov:one"\nguarantee = "one"\nsmoke = ["smoke"]\n')
        with self.assertRaisesRegex(proofs.ProofError, "unknown proof claim"):
            proofs.load_claims(self.catalog, cases)

    def test_invalid_claim_witness(self):
        original = self.catalog.read_text()
        for witness, error in (("absent", "unknown smoke"), ("unmapped", "must map")):
            with self.subTest(witness=witness):
                self.catalog.write_text(original.replace('smoke = ["other"]', f'smoke = ["{witness}"]'))
                with self.assertRaisesRegex(proofs.ProofError, error):
                    self.get_claims()

    def test_invalid_manifest_proofs(self):
        original = self.suite.read_text()
        for syntax in ('[]', '["first", "first"]', '["invalid id"]', '"first"'):
            with self.subTest(syntax=syntax):
                self.suite.write_text(original.replace('["first", "second"]', syntax))
                with self.assertRaisesRegex(run.TestError, "proofs must"):
                    run.load_suites(self.root)

    def test_only_conformance_tests_claim_specification(self):
        self.suite.write_text(self.suite.read_text().replace('[detail]', '[detail]\nbasis = "implementation"'))
        with self.assertRaisesRegex(proofs.ProofError, "only conformance"):
            self.get_claims()

    def test_anchor_validation_requires_actual_unique_provision(self):
        _, catalog = self.get_claims()
        sections = self.root / "sections"
        sections.mkdir()
        source = sections / "chapter.tex"
        source.write_text(r"\provision\label{prov:one}" + "\n" + r"\provision\label{prov:three}")
        proofs.validate_anchors(catalog, self.root)
        source.write_text(r"\provision\label{prov:one}" + "\n" + r"\label{prov:three}")
        with self.assertRaisesRegex(proofs.ProofError, "occurs 0 times"):
            proofs.validate_anchors(catalog, self.root)
        source.write_text(r"\provision\label{prov:one}" + "\n" + r"\provision\label{prov:one}")
        with self.assertRaisesRegex(proofs.ProofError, "occurs 2 times"):
            proofs.validate_anchors(catalog, self.root)
        source.write_text(r"\provision\label{prov:one}" + "\n" + r"\label{prov:one}" + "\n" + r"\provision\label{prov:three}")
        with self.assertRaisesRegex(proofs.ProofError, "reused outside"):
            proofs.validate_anchors(catalog, self.root)

    def test_full_default_and_quick_failure_drill(self):
        compiler = self.root / "compiler"
        compiler.touch()
        observed = []

        def worker(_compiler, cases, root, _timeout, _jobs, failed_ids=None, shared_libraries=None, batch=False):
            self.assertIsNone(shared_libraries)
            self.assertFalse(batch)
            observed.append([c[0] for c in cases])
            if failed_ids is not None:
                failed_ids.add("smoke")
                return 1
            return 0

        with patch.object(run, "ROOT", self.root), patch.object(run, "run_cases", worker):
            stdout, stderr = StringIO(), StringIO()
            with redirect_stdout(stdout), redirect_stderr(stderr):
                self.assertEqual(run.main(["--compiler", str(compiler)]), 0)
                self.assertEqual(run.main(["--compiler", str(compiler), "--quick"]), 1)
            self.assertEqual(observed, [
                ["smoke", "detail", "unmapped", "other"],
                ["smoke", "other"], ["detail"]
            ])
            self.assertIn("DRILL first [prov:one]", stdout.getvalue())
            self.assertIn("DRILL second [prov:one]", stdout.getvalue())
            self.assertNotIn("DRILL third", stdout.getvalue())
            self.assertIn("1 failed", stdout.getvalue())

    def test_strict_audit_fails_unmapped_but_default_is_unchanged(self):
        sections = self.root / "sections"
        sections.mkdir()
        (sections / "chapter.tex").write_text(
            r"\provision\label{prov:one}" + "\n" + r"\provision\label{prov:three}")
        stdout, stderr = StringIO(), StringIO()
        with patch.object(run, "ROOT", self.root), redirect_stdout(stdout), redirect_stderr(stderr):
            self.assertEqual(run.main(["--require-proofs", "--spec", str(self.root)]), 2)
            self.assertEqual(run.main(["--require-proofs", "--spec", str(self.root), "--proof", "first"]), 0)
        self.assertIn("UNMAPPED unmapped", stderr.getvalue())
        self.assertIn("lack reviewed claims", stderr.getvalue())

    def test_list_proof_selection(self):
        stdout = StringIO()
        with patch.object(run, "ROOT", self.root), redirect_stdout(stdout):
            self.assertEqual(run.main(["--list", "--proof", "first"]), 0)
        self.assertEqual(stdout.getvalue().splitlines(), ["smoke", "detail"])


if __name__ == "__main__":
    unittest.main()
