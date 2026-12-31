# NightLights

Working with global monthly and annual nighttime lights, 1992 to the present.

## Getting the data

The full dataset is about 93 GB, so it is not stored in this repository. `fetch.sh` downloads it from HKU DataHub. It needs `curl` and `jq` (`brew install jq`).

Set where the files should go:

```bash
cp config.env.example config.env
```

Edit `NTL_DATA_DIR` in `config.env`, then run:

```bash
./fetch.sh
```

You can also download only part of the dataset, or use a different folder for one run:

```bash
./fetch.sh --annual                       # yearly composites only, about 12 GB
./fetch.sh --monthly --years 2000-2013    # monthly data for some years
./fetch.sh /Volumes/MyDrive/ntl           # a different folder
./fetch.sh --list                         # show the files, download nothing
```

The `NTL_DATA_DIR` environment variable also works. A path given on the command line takes priority over it, and it takes priority over `config.env`.

You can stop the script and rerun it at any time, including after a power cut. It resumes partial files, skips finished ones and checks each file against its published MD5. For a long download on a Mac, `caffeinate -i ./fetch.sh` stops the computer from going to sleep.

### Files

| Name | Contents |
| --- | --- |
| `SVDNB_npp_simulated_YYYY.tif` | Annual composite, 1992–2011 |
| `SVDNB_npp_YYYY.tif` | Annual composite, 2012 onward |
| `YYYY.zip` | Monthly files for one year, 1992–2024 |
| `SVDNB_npp_YYYYMM.tif` | One month, 2025 onward |

Files are GeoTIFFs in WGS 84 at 15 arc-seconds (about 500 m), with ocean masked out. Values are in nW cm⁻² sr⁻¹.

## Data credit

This project uses [The World's First Long-Term Global 500 m-Resolution Monthly VIIRS Nighttime Lights Dataset (1992–Present)](https://datahub.hku.hk/articles/dataset/_b_The_World_s_First_Long-Term_Global_500_m-Resolution_Monthly_VIIRS_Nighttime_Lights_Dataset_1992_Present_b_/31321315), published on HKU DataHub under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).

Dataset:

> Cheng, Hongquan; Zhou, Yuyu; Geng, Mengqing; Li, Xuecao (2026). The World's First Long-Term Global 500 m-Resolution Monthly VIIRS Nighttime Lights Dataset (1992–Present). HKU DataHub. Dataset. https://doi.org/10.25442/hku.31321315.v4

Paper:

> Cheng, H., Geng, M., Li, X., Li, S., Zhao, M., Lin, C., Wang, J., Gong, P., and Zhou, Y. (2026). A temporally consistent global 500 m-resolution monthly VIIRS-like nighttime light dataset (1992–2024). Earth System Science Data, 18, 3449–3479. https://doi.org/10.5194/essd-18-3449-2026

The license in this repository covers the code only, not the dataset.
