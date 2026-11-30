# Get the Poly Haven models for the cluster mesh demo

`tests/clustermesh.earth` scatters four rocks and two plants from [Poly Haven](https://polyhaven.com)
over the terrain. Poly Haven publishes them under the CC0 license, and you can download them
without an account. The models are not stored in this repository.

## Download the models

The script needs Python 3 and Pillow.

```
pip install pillow
python data/polyhaven/fetch.py
```

The script downloads about 95 MB from the Poly Haven API. It writes one folder per model next to
itself, and Git ignores those folders. If a download fails, run the script again. It skips every
model that is complete.

The script changes each glTF file in two ways:

- It removes the offset of each variant in a file that holds several variants. Poly Haven sets
  the variants out in a row, and the cluster mesh layer places each variant at its origin.
- It copies the alpha map of a plant into a PNG version of the color texture and sets the
  material to alpha mask mode. The glTF files from Poly Haven use a color texture without
  alpha, so the leaves would otherwise draw as solid cards.

| Model | Poly Haven page |
| --- | --- |
| `coast_rocks_05` | [Coast Rocks 05](https://polyhaven.com/a/coast_rocks_05) |
| `sand_rocks_small_01` | [Sand Rocks Small 01](https://polyhaven.com/a/sand_rocks_small_01) |
| `namaqualand_boulder_02` | [Namaqualand Boulder 02](https://polyhaven.com/a/namaqualand_boulder_02) |
| `rock_moss_set_01` | [Rock Moss Set 01](https://polyhaven.com/a/rock_moss_set_01) |
| `fern_02` | [Fern 02](https://polyhaven.com/a/fern_02) |
| `grass_medium_01` | [Grass Medium 01](https://polyhaven.com/a/grass_medium_01) |

## Run the demo

```
osgearth_imgui tests/clustermesh.earth --nvgl
```

The first run converts each model to a cluster mesh and stores the result next to the model as
an `.oecm` file. Later runs read those files instead.
