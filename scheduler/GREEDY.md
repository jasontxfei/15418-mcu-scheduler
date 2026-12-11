# Greedy Baseline Results

| Workload | Fastest M4-only (us) | Greedy 150/75 (us) | Greedy 100/100 (us) | Speedup vs fastest M4-only |
| --- | ---: | ---: | ---: | ---: |
| 32 x 64 samples, 4 taps | 279.28 | 319.97 | 396.81 | 0.873x |
| 32 x 64 samples, 8 taps | 436.51 | 497.63 | 570.27 | 0.877x |
| 32 x 64 samples, 16 taps | 779.12 | 848.60 | 978.16 | 0.918x |
| 32 x 64 samples, 32 taps | 1576.99 | 1531.51 | 1886.10 | 1.030x |
| 16 x 128 samples, 4 taps | 264.35 | 299.52 | 370.18 | 0.883x |
| 16 x 128 samples, 8 taps | 414.64 | 476.68 | 591.71 | 0.870x |
| 16 x 128 samples, 16 taps | 729.31 | 829.67 | 1029.40 | 0.879x |
| 16 x 128 samples, 32 taps | 1414.96 | 1524.69 | 1887.22 | 0.928x |
| 8 x 256 samples, 4 taps | 256.88 | 377.73 | 332.49 | 0.773x |
| 8 x 256 samples, 8 taps | 403.71 | 611.07 | 517.35 | 0.780x |
| 8 x 256 samples, 16 taps | 704.40 | 1076.45 | 890.92 | 0.791x |
| 8 x 256 samples, 32 taps | 1333.95 | 2000.85 | 1668.00 | 0.800x |
| 4 x 512 samples, 4 taps | 253.15 | 370.71 | 323.01 | 0.784x |
| 4 x 512 samples, 8 taps | 398.24 | 604.51 | 506.37 | 0.786x |
| 4 x 512 samples, 16 taps | 691.95 | 1070.29 | 871.92 | 0.794x |
| 4 x 512 samples, 32 taps | 1293.44 | 1999.95 | 1618.17 | 0.799x |
| 2 x 1024 samples, 4 taps | 251.28 | 714.72 | 537.04 | 0.468x |
| 2 x 1024 samples, 8 taps | 395.51 | 1171.04 | 888.78 | 0.445x |
| 2 x 1024 samples, 16 taps | 685.72 | 2085.19 | 1578.43 | 0.434x |
| 2 x 1024 samples, 32 taps | 1273.19 | 3917.69 | 2952.22 | 0.431x |
| 32 x 1 samples, 8 taps | 17.12 | 52.61 | 63.03 | 0.325x |
| 32 x 16 samples, 8 taps | 142.11 | 183.95 | 214.29 | 0.773x |
| Mixed sizes, 8 taps | 411.97 | 417.76 | 542.62 | 0.986x |
| Mixed sizes, 32 taps | 1405.89 | 1274.81 | 1704.67 | 1.103x |
| Mixed sizes and taps | 508.56 | 566.93 | 651.24 | 0.897x |
