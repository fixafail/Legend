from pathlib import Path
import tempfile
import unittest

from pipeline_warmup import PipelineWarmup


class PipelineWarmupTest(unittest.TestCase):
    def test_requires_native_success_for_each_family_and_late_variant(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'title.log'
            warmup = PipelineWarmup(['First_', 'Second_'])
            log.write_bytes(b'[D3D12] Declared pipeline First_CS variant=3 warmup=6\n'
                            b'[D3D12] Native state ready First_CS variant=3 library=hit\n')
            warmup.observe(log)
            self.assertFalse(warmup.complete())
            with log.open('ab') as out:
                out.write(b'[D3D12] Declared pipeline Second_CS variant=3 warmup=6\n'
                          b'[D3D12] Worker finished pipeline variant=3\n'
                          b'[D3D12] Native state ready Second_CS var')
            warmup.observe(log)
            self.assertEqual(warmup.counts(), (1, 2))
            self.assertFalse(warmup.complete())
            with log.open('ab') as out:
                out.write(b'iant=3 library=miss\n')
            warmup.observe(log)
            self.assertTrue(warmup.complete())
            with log.open('ab') as out:
                out.write(b'[D3D12] Declared pipeline Second_CS variant=7 warmup=6\n')
            warmup.observe(log)
            self.assertEqual(warmup.counts(), (2, 3))
            self.assertFalse(warmup.complete())


if __name__ == '__main__':
    unittest.main()
