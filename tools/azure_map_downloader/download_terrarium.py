#!/usr/bin/env python3
"""Download AWS Terrain Tiles (Tilezen terrarium) elevation tiles for a bounding box."""

import argparse
import concurrent.futures
import math
import os
import sys
from http import HTTPStatus
from pathlib import Path

import urllib3
from urllib3.exceptions import HTTPError, MaxRetryError
from urllib3.util import Retry, Timeout


TERRARIUM_URL_TEMPLATE = (
    "https://s3.amazonaws.com/elevation-tiles-prod/terrarium/{z}/{x}/{y}.png"
)
MAX_ZOOM = 15  # terrarium coverage cap
MAX_MERCATOR_LATITUDE = 85.05112878
CONNECT_TIMEOUT = 10
READ_TIMEOUT = 60
MAX_REQUEST_ATTEMPTS = 5
RETRYABLE_HTTP_STATUSES = frozenset(
    {
        HTTPStatus.REQUEST_TIMEOUT,
        HTTPStatus.TOO_MANY_REQUESTS,
        HTTPStatus.INTERNAL_SERVER_ERROR,
        HTTPStatus.BAD_GATEWAY,
        HTTPStatus.SERVICE_UNAVAILABLE,
        HTTPStatus.GATEWAY_TIMEOUT,
    }
)


class TerrariumError(RuntimeError):
    pass


def deg2num(lat_deg, lon_deg, zoom):
    """Convert latitude/longitude to an XYZ Web Mercator tile coordinate."""
    lat_rad = math.radians(lat_deg)
    tile_count = 1 << zoom
    x = int((lon_deg + 180.0) / 360.0 * tile_count)
    y = int(
        (1.0 - math.asinh(math.tan(lat_rad)) / math.pi)
        / 2.0
        * tile_count
    )
    return (
        min(max(x, 0), tile_count - 1),
        min(max(y, 0), tile_count - 1),
    )


class TerrariumClient:
    """Download terrarium PNG tiles; 404 is valid missing data (ocean/no-data)."""

    def __init__(self, max_connections):
        retries = Retry(
            total=MAX_REQUEST_ATTEMPTS - 1,
            connect=MAX_REQUEST_ATTEMPTS - 1,
            read=MAX_REQUEST_ATTEMPTS - 1,
            status=MAX_REQUEST_ATTEMPTS - 1,
            allowed_methods=frozenset({"GET"}),
            status_forcelist=RETRYABLE_HTTP_STATUSES,
            backoff_factor=0.5,
            backoff_jitter=0.25,
            respect_retry_after_header=True,
            raise_on_status=False,
        )
        self._http = urllib3.PoolManager(
            num_pools=max_connections,
            maxsize=max_connections,
            block=True,
            timeout=Timeout(
                connect=CONNECT_TIMEOUT,
                read=READ_TIMEOUT,
            ),
            retries=retries,
        )

    def _get(self, url, context):
        try:
            return self._http.request(
                "GET",
                url,
                headers={"User-Agent": "terrarium-tiles-downloader/1.0"},
                preload_content=True,
            )
        except MaxRetryError as error:
            raise TerrariumError(
                f"{context}: transport failed after "
                f"{MAX_REQUEST_ATTEMPTS} attempts ({error})"
            ) from error
        except HTTPError as error:
            raise TerrariumError(f"{context}: transport failed ({error})") from error

    def fetch_tile(self, z, x, y):
        url = TERRARIUM_URL_TEMPLATE.format(z=z, x=x, y=y)
        response = self._get(url, f"Tile z={z} x={x} y={y}")
        try:
            if response.status == HTTPStatus.NOT_FOUND:
                return None  # no data at this coordinate: ocean or missing coverage
            if response.status != HTTPStatus.OK:
                raise TerrariumError(
                    f"Tile z={z} x={x} y={y}: HTTP {response.status} {response.reason}"
                )
            data = response.data
            if not data:
                raise TerrariumError("server returned an empty tile")
            return data
        finally:
            response.close()


def download_tile(client, z, x, y, output_dir, force=False):
    """Download one XYZ tile atomically into output_dir/z/x/y.png (404 = missing)."""
    directory = Path(output_dir, str(z), str(x))
    directory.mkdir(parents=True, exist_ok=True)
    file_path = directory / f"{y}.png"

    if not force and file_path.exists() and file_path.stat().st_size > 0:
        return "skipped", f"Skipped (exists): z={z} x={x} y={y}"

    temporary_path = file_path.with_suffix(".png.part")
    try:
        data = client.fetch_tile(z, x, y)
        if data is None:
            return "missing", f"Missing (404): z={z} x={x} y={y}"
        temporary_path.write_bytes(data)
        os.replace(temporary_path, file_path)
        return "downloaded", f"Downloaded: z={z} x={x} y={y}"
    except (TerrariumError, OSError) as error:
        temporary_path.unlink(missing_ok=True)
        return "failed", f"Failed: z={z} x={x} y={y} - {error}"


def _validate_args(args):
    if args.min_zoom < 0 or args.max_zoom < 0:
        return "Zoom levels cannot be negative."
    if args.min_zoom > args.max_zoom:
        return (
            f"min-zoom ({args.min_zoom}) cannot be greater than "
            f"max-zoom ({args.max_zoom})."
        )
    if args.max_zoom > MAX_ZOOM:
        return f"max-zoom cannot exceed the terrarium coverage cap ({MAX_ZOOM})."
    if args.threads < 1:
        return "threads must be at least 1."
    if not (
        -MAX_MERCATOR_LATITUDE
        <= args.min_lat
        < args.max_lat
        <= MAX_MERCATOR_LATITUDE
    ):
        return (
            "Latitude bounds must be ordered and within "
            f"[-{MAX_MERCATOR_LATITUDE}, {MAX_MERCATOR_LATITUDE}]."
        )
    if not (-180.0 <= args.min_lon < args.max_lon <= 180.0):
        return (
            "Longitude bounds must be ordered and within [-180, 180]."
        )
    return None


def main():
    parser = argparse.ArgumentParser(
        description=(
            "Download AWS Terrain Tiles (terrarium) elevation tiles for a "
            "bounding box across multiple zoom levels. No token required; "
            "HTTP 404 means missing (ocean/no-data), not an error."
        )
    )
    parser.add_argument(
        "--min-lat", type=float, required=True, help="South latitude"
    )
    parser.add_argument(
        "--min-lon", type=float, required=True, help="West longitude"
    )
    parser.add_argument(
        "--max-lat", type=float, required=True, help="North latitude"
    )
    parser.add_argument(
        "--max-lon", type=float, required=True, help="East longitude"
    )
    parser.add_argument(
        "--min-zoom", type=int, required=True, help="Minimum zoom level"
    )
    parser.add_argument(
        "--max-zoom", type=int, required=True, help="Maximum zoom level"
    )
    parser.add_argument(
        "--output", default="tiles", help="Output directory (default: tiles)"
    )
    parser.add_argument(
        "--threads",
        type=int,
        default=4,
        help="Number of concurrent download threads (default: 4)",
    )
    parser.add_argument(
        "--force", action="store_true", help="Force re-download of existing tiles"
    )
    args = parser.parse_args()

    validation_error = _validate_args(args)
    if validation_error:
        print(f"Error: {validation_error}", file=sys.stderr)
        return 2

    client = TerrariumClient(args.threads)

    tasks_metadata = []
    total_tile_count = 0
    print(
        "Calculating tiles for BBox "
        f"[{args.min_lat}, {args.min_lon}] to "
        f"[{args.max_lat}, {args.max_lon}]..."
    )

    for zoom in range(args.min_zoom, args.max_zoom + 1):
        start_x, start_y = deg2num(args.max_lat, args.min_lon, zoom)
        end_x, end_y = deg2num(args.min_lat, args.max_lon, zoom)
        x_range = range(start_x, end_x + 1)
        y_range = range(start_y, end_y + 1)
        total_tile_count += len(x_range) * len(y_range)
        tasks_metadata.append((zoom, x_range, y_range))

    print(f"Zoom levels: {args.min_zoom}-{args.max_zoom}")
    print(f"Total tiles to download: {total_tile_count}")
    print(f"Starting download with {args.threads} threads...")
    if args.force:
        print("Force mode enabled: existing tiles will be overwritten.")

    futures = []
    counters = {"downloaded": 0, "skipped": 0, "missing": 0, "failed": 0}
    try:
        with concurrent.futures.ThreadPoolExecutor(
            max_workers=args.threads
        ) as executor:
            for zoom, x_range, y_range in tasks_metadata:
                for x in x_range:
                    for y in y_range:
                        futures.append(
                            executor.submit(
                                download_tile,
                                client,
                                zoom,
                                x,
                                y,
                                args.output,
                                args.force,
                            )
                        )

            for completed_count, future in enumerate(
                concurrent.futures.as_completed(futures),
                start=1,
            ):
                status, message = future.result()
                counters[status] += 1
                if (
                    status == "failed"
                    or completed_count % 100 == 0
                    or completed_count == total_tile_count
                ):
                    print(f"[{completed_count}/{total_tile_count}] {message}")
    except KeyboardInterrupt:
        print("\nOperation cancelled by user.", file=sys.stderr)
        for future in futures:
            future.cancel()
        return 130

    print(
        "\nDownload complete: "
        f"{counters['downloaded']} downloaded, "
        f"{counters['skipped']} skipped, "
        f"{counters['missing']} missing (404), "
        f"{counters['failed']} failed."
    )
    return 1 if counters["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
