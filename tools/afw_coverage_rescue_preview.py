"""Preview the experimental pass-12 mask-selected current-eye rescue."""
import argparse
import zipfile
from pathlib import Path

import numpy as np
from PIL import Image


def analyze(path: Path, output: Path) -> None:
    with zipfile.ZipFile(path) as archive:
        files = {int(n.rsplit('/', 1)[-1][:3]): n for n in archive.namelist()
                 if n.endswith('.bin') and n.rsplit('/', 1)[-1][:3].isdigit()}
        def stage(number, dtype, shape):
            return np.frombuffer(archive.read(files[number]), dtype).reshape(shape)
        h, w = 512, 1024
        color = stage(134, np.uint8, (h, w, 4)).copy()
        current = stage(127, np.uint8, (h, w, 4))
        previous_valid = stage(132, np.uint8, (h, w))
        current_valid = stage(133, np.uint8, (h, w))
        current_depth = stage(128, '<f4', (h, w))
        rescue = ((previous_valid == 0) & (current_valid != 0) &
                  (current_depth > 0) & np.isfinite(current_depth))
        changed = rescue & np.any(color != current, axis=2)
        old = color.copy()
        color[rescue] = current[rescue]
        output.mkdir(parents=True, exist_ok=True)
        Image.fromarray(old[:, :, :3]).save(output / 'before.png')
        Image.fromarray(color[:, :, :3]).save(output / 'after.png')
        print('AFW coverage rescue candidates:', int(rescue.sum()),
              '| changed pixels:', int(changed.sum()))
        if 'render8640' in path.name:
            x0,y0,x1,y1 = 397,108,520,250
            region = np.s_[y0:y1,x0:x1]
            black_before = np.max(old[region][:,:,:3], axis=2) <= 3
            good_current = np.mean(current[region][:,:,:3], axis=2) > 25
            corrected = changed[region] & black_before & good_current
            print('8640 black wedge pixels rescued:', int(corrected.sum()))


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('pipeline_zip', type=Path)
    parser.add_argument('--out', type=Path, default=Path('afw-rescue-preview'))
    options = parser.parse_args()
    analyze(options.pipeline_zip, options.out)
