import argparse
import concurrent.futures
import json
import math
import os
import re
import sys
import threading
import xml.etree.ElementTree as ElementTree
from http import HTTPStatus
from pathlib import Path
from urllib.parse import urlencode, urljoin, urlparse

import urllib3
from urllib3.exceptions import HTTPError, MaxRetryError
from urllib3.util import Retry, Timeout


CESIUM_API_ROOT = "https://api.cesium.com/v1"
DEFAULT_IMAGERY_ASSET_ID = 2
MAX_MERCATOR_LATITUDE = 85.05112878
CONNECT_TIMEOUT = 10
READ_TIMEOUT = 60
MAX_REQUEST_ATTEMPTS = 5
RETRYABLE_HTTP_STATUSES = frozenset(
    {
        HTTPStatus.REQUEST_TIMEOUT,
        HTTPStatus.TOO_EARLY,
        HTTPStatus.TOO_MANY_REQUESTS,
        HTTPStatus.INTERNAL_SERVER_ERROR,
        HTTPStatus.BAD_GATEWAY,
        HTTPStatus.SERVICE_UNAVAILABLE,
        HTTPStatus.GATEWAY_TIMEOUT,
    }
)


class CesiumIonError(RuntimeError):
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


def tile_xy_to_quadkey(x, y, zoom):
    """Convert an XYZ tile coordinate to the quadkey used by Bing imagery."""
    digits = []
    for level in range(zoom, 0, -1):
        mask = 1 << (level - 1)
        digit = 0
        if x & mask:
            digit += 1
        if y & mask:
            digit += 2
        digits.append(str(digit))
    return "".join(digits)


def _xml_child(element, name):
    for child in element.iter():
        if child.tag.rsplit("}", 1)[-1].lower() == name.lower():
            return child
    return None


def _safe_extension(value, fallback):
    extension = value.lower().lstrip(".")
    if not re.fullmatch(r"[a-z0-9]+", extension):
        return fallback
    return extension


def _extension_from_url(url, fallback):
    return _safe_extension(Path(urlparse(url).path).suffix, fallback)


class CesiumIonImageryClient:
    """Resolve a Cesium ion imagery asset and download its raster tiles."""

    def __init__(self, token, asset_id, max_connections):
        self._token = token
        self._asset_id = asset_id
        self._refresh_lock = threading.Lock()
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
        self._config = self._load_config()
        self._generation = 1

    @property
    def provider_name(self):
        return self._config["provider_name"]

    @property
    def minimum_zoom(self):
        return self._config["minimum_zoom"]

    @property
    def maximum_zoom(self):
        return self._config["maximum_zoom"]

    @property
    def file_extension(self):
        return self._config["file_extension"]

    def _transport_error_detail(self, error):
        reason = getattr(error, "reason", error)
        message = str(reason)
        message = re.sub(
            r"(?i)(access_token|key)=([^&\s]+)",
            r"\1=<redacted>",
            message,
        )
        if self._token:
            message = message.replace(self._token, "<redacted>")
        config = getattr(self, "_config", None)
        if config and config.get("asset_token"):
            message = message.replace(
                config["asset_token"],
                "<redacted>",
            )
        if len(message) > 240:
            message = f"{message[:237]}..."
        return f"{type(reason).__name__}: {message}"

    def _get(self, url, context, headers=None, params=None):
        if params:
            query = urlencode(params)
            url = f"{url}{'&' if '?' in url else '?'}{query}"
        request_headers = {
            "User-Agent": "cesium-ion-map-downloader/1.0",
            **(headers or {}),
        }
        try:
            return self._http.request(
                "GET",
                url,
                headers=request_headers,
                preload_content=True,
            )
        except MaxRetryError as error:
            detail = self._transport_error_detail(error)
            raise CesiumIonError(
                f"{context}: transport failed after "
                f"{MAX_REQUEST_ATTEMPTS} attempts ({detail})"
            ) from error
        except HTTPError as error:
            detail = self._transport_error_detail(error)
            raise CesiumIonError(
                f"{context}: transport failed ({detail})"
            ) from error

    @staticmethod
    def _require_success(response, context):
        if response.status == HTTPStatus.OK:
            return
        status_code = response.status
        reason = response.reason
        response.close()
        raise CesiumIonError(f"{context}: HTTP {status_code} {reason}")

    def _load_endpoint(self):
        endpoint_url = (
            f"{CESIUM_API_ROOT}/assets/{self._asset_id}/endpoint"
        )
        response = self._get(
            endpoint_url,
            "Unable to resolve Cesium ion asset",
            headers={"Authorization": f"Bearer {self._token}"},
        )
        self._require_success(response, "Unable to resolve Cesium ion asset")
        try:
            endpoint = json.loads(response.data)
        except (json.JSONDecodeError, UnicodeDecodeError) as error:
            raise CesiumIonError(
                "Cesium ion returned invalid endpoint metadata"
            ) from error
        finally:
            response.close()

        if endpoint.get("type") != "IMAGERY":
            asset_type = endpoint.get("type", "unknown")
            raise CesiumIonError(
                f"Asset {self._asset_id} is {asset_type}, not IMAGERY"
            )
        return endpoint

    def _load_config(self):
        endpoint = self._load_endpoint()
        external_type = endpoint.get("externalType")
        if external_type == "BING":
            return self._load_bing_config(endpoint)
        if external_type in (None, "TMS"):
            return self._load_tms_config(endpoint, external_type)
        raise CesiumIonError(
            "Unsupported Cesium ion imagery provider "
            f"{external_type!r}; use a Bing or TMS imagery asset"
        )

    def _load_bing_config(self, endpoint):
        options = endpoint.get("options") or {}
        base_url = options.get("url")
        key = options.get("key")
        if not base_url or not key:
            raise CesiumIonError(
                "Cesium ion returned incomplete Bing imagery credentials"
            )

        map_style = options.get("mapStyle", "Aerial")
        metadata_url = urljoin(
            f"{base_url.rstrip('/')}/",
            f"REST/v1/Imagery/Metadata/{map_style}",
        )
        params = {
            "incl": "ImageryProviders",
            "key": key,
            "uriScheme": options.get("tileProtocol", "https").rstrip(":"),
        }
        if options.get("mapLayer"):
            params["mapLayer"] = options["mapLayer"]
        if options.get("culture"):
            params["culture"] = options["culture"]

        response = self._get(
            metadata_url,
            "Unable to read Bing imagery metadata",
            params=params,
        )
        self._require_success(response, "Unable to read Bing imagery metadata")
        try:
            metadata = json.loads(response.data)
        except (json.JSONDecodeError, UnicodeDecodeError) as error:
            raise CesiumIonError(
                "Bing returned invalid imagery metadata"
            ) from error
        finally:
            response.close()

        try:
            resource_sets = metadata["resourceSets"]
            if len(resource_sets) != 1:
                raise ValueError
            resources = resource_sets[0]["resources"]
            if len(resources) != 1:
                raise ValueError
            resource = resources[0]
            image_url = resource["imageUrl"]
            subdomains = resource["imageUrlSubdomains"]
            minimum_zoom = int(resource["zoomMin"])
            maximum_zoom = int(resource["zoomMax"])
            if not subdomains:
                raise ValueError
        except (KeyError, TypeError, ValueError) as error:
            raise CesiumIonError(
                "Bing returned incomplete imagery metadata"
            ) from error

        return {
            "kind": "bing",
            "provider_name": "Cesium World Imagery (Bing Maps Aerial)",
            "base_url": base_url,
            "image_url": image_url,
            "subdomains": tuple(subdomains),
            "culture": options.get("culture", ""),
            "minimum_zoom": minimum_zoom,
            "maximum_zoom": maximum_zoom,
            "file_extension": _extension_from_url(image_url, "jpg"),
        }

    def _load_tms_config(self, endpoint, external_type):
        options = endpoint.get("options") or {}
        if external_type == "TMS":
            base_url = options.get("url")
            asset_token = None
        else:
            base_url = endpoint.get("url")
            asset_token = endpoint.get("accessToken")
        if not base_url:
            raise CesiumIonError(
                "Cesium ion returned an incomplete TMS endpoint"
            )

        metadata_url = urljoin(
            f"{base_url.rstrip('/')}/",
            "tilemapresource.xml",
        )
        params = {"access_token": asset_token} if asset_token else None
        response = self._get(
            metadata_url,
            "Unable to read TMS imagery metadata",
            params=params,
        )
        self._require_success(response, "Unable to read TMS imagery metadata")
        try:
            root = ElementTree.fromstring(response.data)
        except ElementTree.ParseError as error:
            raise CesiumIonError(
                "TMS returned invalid tilemapresource.xml"
            ) from error
        finally:
            response.close()

        tile_format = _xml_child(root, "TileFormat")
        tile_sets = _xml_child(root, "TileSets")
        if tile_format is None or tile_sets is None:
            raise CesiumIonError(
                "TMS metadata is missing TileFormat or TileSets"
            )

        profile = tile_sets.get("profile")
        if profile not in ("mercator", "global-mercator"):
            raise CesiumIonError(
                f"TMS profile {profile!r} is not Web Mercator"
            )

        try:
            zoom_levels = sorted(
                int(tile_set.get("order"))
                for tile_set in tile_sets
                if tile_set.tag.rsplit("}", 1)[-1].lower() == "tileset"
            )
            if not zoom_levels:
                raise ValueError
        except (TypeError, ValueError) as error:
            raise CesiumIonError(
                "TMS metadata has no valid zoom levels"
            ) from error

        extension = _safe_extension(
            options.get("fileExtension")
            or tile_format.get("extension")
            or "",
            "png",
        )
        return {
            "kind": "tms",
            "provider_name": f"Cesium ion imagery asset {self._asset_id}",
            "base_url": base_url,
            "asset_token": asset_token,
            "minimum_zoom": zoom_levels[0],
            "maximum_zoom": zoom_levels[-1],
            "file_extension": extension,
        }

    @staticmethod
    def _bing_tile_request(config, z, x, y):
        subdomains = config["subdomains"]
        subdomain = subdomains[(x + y + z) % len(subdomains)]
        image_url = config["image_url"]
        image_url = image_url.replace(
            "{quadkey}",
            tile_xy_to_quadkey(x, y, z),
        )
        image_url = image_url.replace("{subdomain}", subdomain)
        image_url = image_url.replace("{culture}", config["culture"])
        return urljoin(config["base_url"], image_url), {"n": "z"}

    @staticmethod
    def _tms_tile_request(config, z, x, y):
        reverse_y = (1 << z) - y - 1
        tile_url = urljoin(
            f"{config['base_url'].rstrip('/')}/",
            f"{z}/{x}/{reverse_y}.{config['file_extension']}",
        )
        asset_token = config["asset_token"]
        params = {"access_token": asset_token} if asset_token else None
        return tile_url, params

    def _refresh_if_stale(self, generation):
        with self._refresh_lock:
            if generation != self._generation:
                return
            config = self._load_config()
            self._config = config
            self._generation += 1

    def open_tile(self, z, x, y):
        """Return a streaming response for one XYZ tile."""
        for attempt in range(2):
            config = self._config
            generation = self._generation
            if config["kind"] == "bing":
                tile_url, params = self._bing_tile_request(
                    config,
                    z,
                    x,
                    y,
                )
            else:
                tile_url, params = self._tms_tile_request(
                    config,
                    z,
                    x,
                    y,
                )

            response = self._get(
                tile_url,
                f"Tile z={z} x={x} y={y}",
                params=params,
            )
            status_code = response.status
            if status_code not in (
                HTTPStatus.UNAUTHORIZED,
                HTTPStatus.FORBIDDEN,
            ):
                self._require_success(
                    response,
                    f"Tile z={z} x={x} y={y}",
                )
                return response

            response.close()
            if attempt == 0:
                self._refresh_if_stale(generation)

        raise CesiumIonError(
            f"Tile z={z} x={x} y={y}: authorization failed after refresh"
        )


def download_tile(client, z, x, y, output_dir, force=False):
    """Download one XYZ tile atomically into output_dir/z/x/y.<extension>."""
    directory = Path(output_dir, str(z), str(x))
    directory.mkdir(parents=True, exist_ok=True)
    file_path = directory / f"{y}.{client.file_extension}"

    if not force and file_path.exists() and file_path.stat().st_size > 0:
        return "skipped", f"Skipped (exists): z={z} x={x} y={y}"

    temporary_path = file_path.with_suffix(f"{file_path.suffix}.part")
    try:
        response = client.open_tile(z, x, y)
        try:
            tile_data = response.data
        finally:
            response.close()
        if not tile_data:
            raise CesiumIonError("server returned an empty tile")
        temporary_path.write_bytes(tile_data)
        os.replace(temporary_path, file_path)
        return "downloaded", f"Downloaded: z={z} x={x} y={y}"
    except (CesiumIonError, OSError) as error:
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
    if args.threads < 1:
        return "threads must be at least 1."
    if args.asset_id < 1:
        return "asset-id must be a positive integer."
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
            "Download Cesium ion imagery tiles for a bounding box across "
            "multiple zoom levels."
        )
    )
    parser.add_argument(
        "--asset-id",
        type=int,
        default=DEFAULT_IMAGERY_ASSET_ID,
        help=(
            "Cesium ion imagery asset ID "
            f"(default: {DEFAULT_IMAGERY_ASSET_ID}, World Imagery)"
        ),
    )
    parser.add_argument(
        "--min-lat",
        type=float,
        required=True,
        help="South latitude",
    )
    parser.add_argument(
        "--min-lon",
        type=float,
        required=True,
        help="West longitude",
    )
    parser.add_argument(
        "--max-lat",
        type=float,
        required=True,
        help="North latitude",
    )
    parser.add_argument(
        "--max-lon",
        type=float,
        required=True,
        help="East longitude",
    )
    parser.add_argument(
        "--min-zoom",
        type=int,
        required=True,
        help="Minimum zoom level",
    )
    parser.add_argument(
        "--max-zoom",
        type=int,
        required=True,
        help="Maximum zoom level",
    )
    parser.add_argument(
        "--output",
        default="tiles",
        help="Output directory (default: tiles)",
    )
    parser.add_argument(
        "--threads",
        type=int,
        default=4,
        help="Number of concurrent download threads (default: 4)",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Force re-download of existing tiles",
    )
    args = parser.parse_args()

    validation_error = _validate_args(args)
    if validation_error:
        print(f"Error: {validation_error}", file=sys.stderr)
        return 2

    token = os.getenv("CESIUM_TOKEN")
    if not token:
        print(
            "Error: CESIUM_TOKEN environment variable is not set.",
            file=sys.stderr,
        )
        return 2

    try:
        client = CesiumIonImageryClient(
            token,
            args.asset_id,
            args.threads,
        )
    except CesiumIonError as error:
        print(f"Error initializing Cesium ion: {error}", file=sys.stderr)
        return 1

    if (
        args.min_zoom < client.minimum_zoom
        or args.max_zoom > client.maximum_zoom
    ):
        print(
            "Error: Requested zoom range "
            f"{args.min_zoom}-{args.max_zoom}, but asset {args.asset_id} "
            f"supports {client.minimum_zoom}-{client.maximum_zoom}.",
            file=sys.stderr,
        )
        return 2

    tasks_metadata = []
    total_tile_count = 0
    print(
        "Calculating tiles for BBox "
        f"[{args.min_lat}, {args.min_lon}] to "
        f"[{args.max_lat}, {args.max_lon}]..."
    )

    for zoom in range(args.min_zoom, args.max_zoom + 1):
        start_x, start_y = deg2num(
            args.max_lat,
            args.min_lon,
            zoom,
        )
        end_x, end_y = deg2num(
            args.min_lat,
            args.max_lon,
            zoom,
        )
        x_range = range(start_x, end_x + 1)
        y_range = range(start_y, end_y + 1)
        total_tile_count += len(x_range) * len(y_range)
        tasks_metadata.append((zoom, x_range, y_range))

    print(f"Provider: {client.provider_name}")
    print(f"Zoom levels: {args.min_zoom}-{args.max_zoom}")
    print(f"Total tiles to download: {total_tile_count}")
    print(f"Output extension: .{client.file_extension}")
    print(f"Starting download with {args.threads} threads...")
    if args.force:
        print("Force mode enabled: existing tiles will be overwritten.")

    futures = []
    counters = {"downloaded": 0, "skipped": 0, "failed": 0}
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
                    print(
                        f"[{completed_count}/{total_tile_count}] {message}"
                    )
    except KeyboardInterrupt:
        print("\nOperation cancelled by user.", file=sys.stderr)
        for future in futures:
            future.cancel()
        return 130

    print(
        "\nDownload complete: "
        f"{counters['downloaded']} downloaded, "
        f"{counters['skipped']} skipped, "
        f"{counters['failed']} failed."
    )
    return 1 if counters["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
