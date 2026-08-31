#!/bin/bash
python download_terrarium.py \
  --min-lat 39.740466 --min-lon 30.467101 \
  --max-lat 39.81863 --max-lon 30.614928 \
  --min-zoom 1 --max-zoom 15 \
  --output "./outputs/eskisehir_terrarium" \
  --threads 16 \
  --force
