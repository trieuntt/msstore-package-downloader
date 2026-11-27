"""
ms_store_api.py
───────────────
Module kết nối trực tiếp đến Microsoft FE3 SOAP API (Windows Update Protocol)
để lấy link tải gói cài đặt Microsoft Store (.appx, .msix, .msixbundle, ...).

Không phụ thuộc vào bất kỳ dịch vụ bên thứ 3 nào (RG-AdGuard hay web proxy).
"""

import base64
import hashlib
import html
import os
import re
import shutil
import time
import xml.etree.ElementTree as ET
import zipfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from typing import Optional

import requests
import urllib3
from requests.adapters import HTTPAdapter
from urllib3.util.retry import Retry

# Tắt cảnh báo SSL cho máy chủ nội bộ Windows Update
urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

from soap_templates import (
    RELEASE_TYPE_RETAIL,
    RING_MAP,
    build_get_cookie_soap,
    build_get_file_url_soap,
    build_sync_updates_soap,
)

# ═══════════════════════════════════════════════════════════════════════════════
# Constants
# ═══════════════════════════════════════════════════════════════════════════════
FE3_URL = "https://fe3.delivery.mp.microsoft.com/ClientWebService/client.asmx"
FE3_SECURED_URL = FE3_URL + "/secured"
DISPLAY_CATALOG_URL = (
    "https://displaycatalog.mp.microsoft.com/v7.0/products/{product_id}"
    "?market=US&languages=en-us"
)

SOAP_HEADERS = {
    "Content-Type": "application/soap+xml; charset=utf-8",
    "Cache-Control": "no-cache, no-store",
    "Pragma": "no-cache",
}
REST_HEADERS = {
    "Cache-Control": "no-cache, no-store",
    "Pragma": "no-cache",
}
NS_CWS = "http://www.microsoft.com/SoftwareDistribution/Server/ClientWebService"
CDN_WORKERS = 8          # số luồng song song khi phân giải link CDN
DOWNLOAD_CHUNK_SIZE = 256 * 1024   # 256 KB stream chunk (giảm overhead vòng lặp Python)
HASH_CHUNK_SIZE = 1024 * 1024      # 1 MB buffer khi băm file trên đĩa

# Pre-compiled regex patterns (tránh biên dịch lại trong vòng lặp parse XML/JSON)
_RE_WUCAT = re.compile(r'"WuCategoryId"\s*:\s*"([0-9a-fA-F-]{36})"')
_RE_UPDATE_INFO = re.compile(r"<UpdateInfo>(.*?)</UpdateInfo>", re.DOTALL)
_RE_UPDATE_BLOCK = re.compile(r"<Update>(.*?)</Update>", re.DOTALL)
_RE_ID = re.compile(r"<ID>(\d+)</ID>")
_RE_UPDATE_ID = re.compile(r'UpdateID="([0-9a-fA-F-]{36})"')
_RE_REV = re.compile(r'RevisionNumber="(\d+)"')
_RE_FILE_TAG = re.compile(r"<File\s+([^>]*?)>(.*?)</File>|<File\s+([^>]*?)/>", re.DOTALL)
_RE_FILE_NAME = re.compile(r'FileName="([^"]+)"')
_RE_INSTALLER_ID = re.compile(r'InstallerSpecificIdentifier="([^"]+)"')
_RE_FILE_SIZE = re.compile(r'Size="(\d+)"')
_RE_DIGEST = re.compile(r'Digest="([^"]+)"')
_RE_SHA256 = re.compile(r"<AdditionalDigest[^>]*>([^<]+)</AdditionalDigest>")

_RE_PID_EXACT = re.compile(r"[A-Za-z0-9]{12}")
_RE_PID_DETAIL = re.compile(r"/detail/([A-Za-z0-9]{12})(?:[/?#&]|$)", re.IGNORECASE)
_RE_PID_PARAM = re.compile(r"productId[=/]([A-Za-z0-9]{12})(?:[/?#&]|$)", re.IGNORECASE)
_RE_PID_SLASH = re.compile(r"/([A-Za-z0-9]{12})(?:[?#&]|$)")
_RE_PID_STORE9 = re.compile(r"\b(9[A-Za-z0-9]{11})\b")
_RE_URL_ORIGIN = re.compile(r"^[a-zA-Z]+://[^/]+")
_RE_PID_WORD = re.compile(r"\b([A-Za-z0-9]{12})\b")


# ═══════════════════════════════════════════════════════════════════════════════
# Errors
# ═══════════════════════════════════════════════════════════════════════════════
class StoreError(Exception):
    """Lỗi mang khoá i18n + tham số, để giao diện dịch theo ngôn ngữ đang chọn."""

    def __init__(self, key: str, **params):
        super().__init__(key)
        self.key = key
        self.params = params


# ═══════════════════════════════════════════════════════════════════════════════
# Data classes
# ═══════════════════════════════════════════════════════════════════════════════
@dataclass
class PackageFile:
    """Đại diện cho một gói/file có thể tải được."""
    name: str                   # Tên file đầy đủ (vd: Microsoft.WindowsStore_...msixbundle)
    size: int = 0               # Kích thước (bytes)
    digest: str = ""            # SHA-1 digest (Base64)
    digest_sha256: str = ""     # SHA-256 digest (Base64)
    update_id: str = ""         # UpdateID (GUID)
    revision: str = "1"         # RevisionNumber
    download_url: str = ""      # URL tải trực tiếp từ CDN Microsoft
    file_guid: str = ""         # GUID định danh file gốc

    @property
    def extension(self) -> str:
        parts = self.name.rsplit(".", 1)
        return parts[-1].lower() if len(parts) > 1 else ""

    @property
    def size_str(self) -> str:
        if self.size == 0:
            return "N/A"
        if self.size < 1024:
            return f"{self.size} B"
        elif self.size < 1024 * 1024:
            return f"{self.size / 1024:.1f} KB"
        elif self.size < 1024 * 1024 * 1024:
            return f"{self.size / (1024 * 1024):.1f} MB"
        else:
            return f"{self.size / (1024 * 1024 * 1024):.2f} GB"


@dataclass
class ProductInfo:
    """Thông tin sản phẩm từ DisplayCatalog."""
    product_id: str
    title: str = "Unknown"
    publisher: str = ""
    wu_category_id: str = ""


class DownloadCancelledError(Exception):
    """Raised when a download is cancelled by the user."""


# ═══════════════════════════════════════════════════════════════════════════════
# API Client
# ═══════════════════════════════════════════════════════════════════════════════
class MSStoreAPI:
    """Client gọi trực tiếp Microsoft FE3 Windows Update SOAP API."""

    def __init__(self):
        self.session = requests.Session()
        self.session.verify = False  # Bỏ qua xác thực chứng chỉ FE3
        retry_strategy = Retry(
            total=3,
            connect=3,
            read=2,
            status=3,
            backoff_factor=0.5,
            status_forcelist=(429, 500, 502, 503, 504),
            allowed_methods=frozenset(["GET", "POST"]),
            raise_on_status=False,
        )
        adapter = HTTPAdapter(
            pool_connections=CDN_WORKERS,
            pool_maxsize=CDN_WORKERS * 2,
            max_retries=retry_strategy,
        )
        self.session.mount("https://", adapter)
        self.session.mount("http://", adapter)

    def close(self):
        """Close the underlying HTTP session."""
        try:
            self.session.close()
        except Exception:
            pass

    # ───────────────────────────────────────────────────────────────────────
    # Bước 0: Tra cứu thông tin sản phẩm qua DisplayCatalog
    # ───────────────────────────────────────────────────────────────────────
    def get_product_info(self, product_id: str) -> ProductInfo:
        """Truy vấn Microsoft DisplayCatalog API để lấy WuCategoryId."""
        url = DISPLAY_CATALOG_URL.format(product_id=product_id)
        resp = self.session.get(url, headers=REST_HEADERS, timeout=(10, 15))
        if resp.status_code == 404:
            raise StoreError("err_app_not_found", id=product_id)
        resp.raise_for_status()

        data = resp.json()
        product = data.get("Product", {})

        localized = product.get("LocalizedProperties", [{}])
        title = localized[0].get("ProductTitle", "Unknown") if localized else "Unknown"
        publisher = localized[0].get("PublisherName", "") if localized else ""

        # WuCategoryId
        wu_cat_id = ""
        m = _RE_WUCAT.search(resp.text)
        if m:
            wu_cat_id = m.group(1)

        if not wu_cat_id:
            raise StoreError("err_no_wucat", title=title)

        return ProductInfo(
            product_id=product_id,
            title=title,
            publisher=publisher,
            wu_category_id=wu_cat_id,
        )

    # ───────────────────────────────────────────────────────────────────────
    # Bước 1: Lấy session cookie (luôn lấy mới mỗi lần tra cứu)
    # ───────────────────────────────────────────────────────────────────────
    def _get_cookie(self) -> str:
        """Gửi GetCookie SOAP request → nhận EncryptedData token mới nhất."""
        body = build_get_cookie_soap()
        resp = self.session.post(
            FE3_URL, data=body, headers=SOAP_HEADERS, timeout=(10, 15)
        )
        resp.raise_for_status()

        root = ET.fromstring(resp.text)
        el = root.find(f".//{{{NS_CWS}}}EncryptedData")
        if el is None or not el.text:
            raise StoreError("err_cookie")
        return el.text

    # ───────────────────────────────────────────────────────────────────────
    # Bước 2: SyncUpdates — lấy danh sách packages
    # ───────────────────────────────────────────────────────────────────────
    def _sync_updates(
        self, cookie: str, wu_cat_id: str, ring: str
    ) -> list[PackageFile]:
        """Đồng bộ metadata các gói qua SyncUpdates."""
        flight_ring = RING_MAP.get(ring, "Retail")
        body = build_sync_updates_soap(
            cookie=cookie,
            wu_cat_id=wu_cat_id,
            release_type=RELEASE_TYPE_RETAIL,
            flight_ring=flight_ring,
        )

        resp = self.session.post(
            FE3_URL, data=body, headers=SOAP_HEADERS, timeout=(10, 30)
        )
        resp.raise_for_status()

        raw_xml = resp.text

        # 1. Parse UpdateIdentity (UpdateID, Revision) từ <UpdateInfo> theo ID
        id_to_identity = {}
        for b in _RE_UPDATE_INFO.findall(raw_xml):
            id_m = _RE_ID.search(b)
            uid_m = _RE_UPDATE_ID.search(b)
            if id_m and uid_m:
                rev_m = _RE_REV.search(b)
                id_to_identity[id_m.group(1)] = (uid_m.group(1), rev_m.group(1) if rev_m else "1")

        # 2. Parse File details từ <Update> theo cùng ID
        packages: list[PackageFile] = []

        for b in _RE_UPDATE_BLOCK.findall(raw_xml):
            id_m = _RE_ID.search(b)
            if not id_m:
                continue
            int_id = id_m.group(1)
            identity = id_to_identity.get(int_id)
            if identity is None:
                continue

            update_id, revision = identity
            inner = html.unescape(b)

            for f_m in _RE_FILE_TAG.finditer(inner):
                if f_m.group(1) is not None:
                    attrs = f_m.group(1)
                    body = f_m.group(2) or ""
                else:
                    attrs = f_m.group(3) or ""
                    body = ""

                fname_m = _RE_FILE_NAME.search(attrs)
                installer_m = _RE_INSTALLER_ID.search(attrs)
                size_m = _RE_FILE_SIZE.search(attrs)
                digest_m = _RE_DIGEST.search(attrs)
                sha256_m = _RE_SHA256.search(body) if body else None

                fn = fname_m.group(1) if fname_m else ""
                ins = installer_m.group(1) if installer_m else ""
                sz = int(size_m.group(1)) if size_m else 0
                dg = digest_m.group(1) if digest_m else ""
                dg256 = sha256_m.group(1).strip() if sha256_m else ""

                ext = fn.rsplit(".", 1)[-1] if "." in fn else ""
                if ins:
                    real_name = f"{ins}.{ext}" if ext and not ins.endswith(f".{ext}") else ins
                else:
                    real_name = fn

                # file_guid để map với URL download
                file_guid = fn.split(".", 1)[0] if "." in fn else fn

                packages.append(PackageFile(
                    name=real_name,
                    size=sz,
                    digest=dg,
                    digest_sha256=dg256,
                    update_id=update_id,
                    revision=revision,
                    file_guid=file_guid,
                ))

        return packages

    # ───────────────────────────────────────────────────────────────────────
    # Bước 3: GetExtendedUpdateInfo2 — lấy URL tải CDN kèm FileDigest
    # ───────────────────────────────────────────────────────────────────────
    def _get_download_locations_for_update(
        self, update_id: str, revision: str, ring: str
    ) -> tuple[dict[str, str], list[str]]:
        """
        Truy vấn danh sách vị trí tải CDN cho một UpdateID.
        Trả về: (digest_to_url, all_urls)
        Có cơ chế thử lại nếu gặp lỗi mạng hoặc phản hồi rỗng tạm thời.
        """
        flight_ring = RING_MAP.get(ring, "Retail")

        for attempt in range(2):
            body = build_get_file_url_soap(
                update_id=update_id,
                revision=revision,
                release_type=RELEASE_TYPE_RETAIL,
                flight_ring=flight_ring,
            )
            try:
                resp = self.session.post(
                    FE3_SECURED_URL,
                    data=body,
                    headers=SOAP_HEADERS,
                    timeout=(10, 20),
                )
                if resp.status_code != 200:
                    if attempt == 0:
                        time.sleep(0.4)
                    continue

                root = ET.fromstring(resp.text)
                digest_to_url: dict[str, str] = {}
                urls: list[str] = []
                fallback_urls: list[str] = []

                for elem in root.iter():
                    tag = elem.tag
                    if tag == "FileLocation" or tag.endswith("}FileLocation"):
                        f_digest = ""
                        f_url = ""
                        for child in elem:
                            ctag = child.tag
                            if (ctag == "FileDigest" or ctag.endswith("}FileDigest")) and child.text:
                                f_digest = child.text.strip()
                            elif (ctag == "Url" or ctag.endswith("}Url")) and child.text:
                                txt = child.text.strip()
                                if txt.startswith("http"):
                                    f_url = txt
                        if f_url:
                            urls.append(f_url)
                            if f_digest:
                                digest_to_url[f_digest] = f_url
                    elif (tag == "Url" or tag.endswith("}Url")) and elem.text:
                        txt = elem.text.strip()
                        if txt.startswith("http"):
                            fallback_urls.append(txt)

                if not urls and fallback_urls:
                    urls = fallback_urls

                if urls:
                    return digest_to_url, urls
            except Exception:
                if attempt == 0:
                    time.sleep(0.4)

        return {}, []

    # ───────────────────────────────────────────────────────────────────────
    # Public: Search pipeline đầy đủ
    # ───────────────────────────────────────────────────────────────────────
    def search(
        self,
        query: str,
        ring: str = "Retail",
        on_status: Optional[callable] = None,
    ) -> tuple[ProductInfo, list[PackageFile]]:
        """
        Pipeline hoàn chỉnh:
        ProductID → (DisplayCatalog || GetCookie) → SyncUpdates → GetExtendedUpdateInfo2.
        """
        def status(key: str, **params):
            """Báo tiến trình dưới dạng (khoá i18n, tham số)."""
            if on_status:
                on_status(key, params)

        product_id = self._extract_product_id(query)
        status("prog_lookup", id=product_id)

        pool = ThreadPoolExecutor(max_workers=CDN_WORKERS)
        pool_wait = True
        try:
            # 0 & 1: Chạy song song DisplayCatalog và GetCookie vì độc lập nhau
            fut_cookie = pool.submit(self._get_cookie)
            try:
                info = self.get_product_info(product_id)
            except Exception:
                fut_cookie.cancel()
                pool_wait = False
                raise
            status("prog_found", title=info.title, publisher=info.publisher)

            status("prog_cookie")
            cookie = fut_cookie.result()
            status("prog_cookie_ok")

            # 2. SyncUpdates
            status("prog_sync", ring=ring)
            packages = self._sync_updates(cookie, info.wu_category_id, ring)
            status("prog_sync_ok", n=len(packages))

            # 3. Lấy URL download nhóm theo unique update_id
            unique_updates: dict[str, str] = {}  # update_id -> revision
            for p in packages:
                if p.update_id:
                    unique_updates[p.update_id] = p.revision

            status("prog_resolve", n=len(unique_updates))
            resolved_locations: dict[str, tuple[dict[str, str], list[str]]] = {}
            total = len(unique_updates)
            if total:
                futures = {
                    pool.submit(self._get_download_locations_for_update, uid, rev, ring): uid
                    for uid, rev in unique_updates.items()
                }
                for done, fut in enumerate(as_completed(futures), start=1):
                    resolved_locations[futures[fut]] = fut.result()
                    if done % 5 == 0 or done == total:
                        status("prog_cdn", done=done, total=total)
        finally:
            pool.shutdown(wait=pool_wait, cancel_futures=not pool_wait)

        # Gán URL vào từng PackageFile:
        # Ưu tiên 1: Khớp chính xác mã băm SHA-1 (FileDigest == pkg.digest)
        # Ưu tiên 2: Khớp file_guid trong URL
        # Ưu tiên 3: Chỉ dùng urls[0] khi UpdateID đó có đúng 1 file duy nhất
        ready_packages = []
        for pkg in packages:
            digest_map, urls = resolved_locations.get(pkg.update_id, ({}, []))
            matched_url = self._match_package_url(pkg, digest_map, urls)
            if matched_url:
                pkg.download_url = matched_url
                ready_packages.append(pkg)

        status("prog_done", n=len(ready_packages))
        return info, ready_packages

    @staticmethod
    def _match_package_url(
        pkg: PackageFile, digest_map: dict[str, str], urls: list[str]
    ) -> str:
        """Match the exact CDN URL for a PackageFile from resolved update locations."""
        if pkg.digest and pkg.digest in digest_map:
            return digest_map[pkg.digest]
        if pkg.file_guid:
            fg_lower = pkg.file_guid.lower()
            for u in urls:
                if fg_lower in u.lower():
                    return u
        if len(urls) == 1:
            return urls[0]
        return ""

    def refresh_package_url(self, pkg: PackageFile, ring: str = "Retail") -> str:
        """Re-resolve a fresh CDN URL for a single PackageFile via UpdateID."""
        if not pkg.update_id:
            return ""
        digest_map, urls = self._get_download_locations_for_update(
            pkg.update_id, pkg.revision, ring
        )
        return self._match_package_url(pkg, digest_map, urls)

    # ───────────────────────────────────────────────────────────────────────
    # Download (HTTP Range Resume + Atomic .part + SHA-256 / SHA-1)
    # ───────────────────────────────────────────────────────────────────────
    @staticmethod
    def _select_hasher(
        expected_digest: str = "",
        expected_digest_sha256: str = "",
    ) -> tuple[object, str, str]:
        """Chọn hasher (ưu tiên SHA-256, fallback SHA-1). Trả về (hasher, target_exp, algo)."""
        exp256 = expected_digest_sha256.strip() if expected_digest_sha256 else ""
        if exp256:
            return hashlib.sha256(), exp256, "SHA-256"
        exp1 = expected_digest.strip() if expected_digest else ""
        if exp1:
            return hashlib.sha1(), exp1, "SHA-1"
        return None, "", ""

    @staticmethod
    def _digest_matches(hasher, target_exp: str) -> tuple[bool, str]:
        """So sánh digest của hasher với chuỗi mong đợi (Base64 hoặc Hex)."""
        act_b64 = base64.b64encode(hasher.digest()).decode("ascii")
        if target_exp == act_b64:
            return True, act_b64
        act_hex = hasher.hexdigest()
        return target_exp.lower() == act_hex.lower(), act_b64

    @staticmethod
    def _verify_file_digest(
        file_path: str,
        expected_digest: str = "",
        expected_digest_sha256: str = "",
    ) -> bool:
        """Kiểm tra mã băm: ưu tiên SHA-256, tự động fallback sang SHA-1 (hỗ trợ Base64 và Hex)."""
        if not os.path.isfile(file_path):
            return False

        hasher, target_exp, _ = MSStoreAPI._select_hasher(
            expected_digest, expected_digest_sha256
        )
        if hasher is None:
            return True

        try:
            with open(file_path, "rb") as f:
                while chunk := f.read(HASH_CHUNK_SIZE):
                    hasher.update(chunk)
        except OSError:
            return False

        ok, _ = MSStoreAPI._digest_matches(hasher, target_exp)
        return ok

    def _open_stream(self, url: str, headers: dict):
        try:
            return self.session.get(url, headers=headers, stream=True, timeout=(10, 30))
        except requests.exceptions.RequestException as e:
            raise IOError(f"Network error: {e}") from e

    def download_file(
        self,
        url: str,
        save_path: str,
        on_progress: Optional[callable] = None,
        cancel_check: Optional[callable] = None,
        expected_size: int = 0,
        expected_digest: str = "",
        expected_digest_sha256: str = "",
    ):
        """
        Tải file từ Microsoft CDN:
        - Hỗ trợ Resume tải nối qua HTTP Range nếu có file dở dang `<save_path>.part`.
        - Kiểm tra toàn vẹn (ưu tiên SHA-256, tự động fallback sang SHA-1, hỗ trợ Base64 hoặc Hex).
        - Giữ lại file .part khi ngắt kết nối hoặc Cancel để có thể tải tiếp.
        - Đổi tên nguyên tử sang `save_path` khi hoàn tất và xác thực thành công.
        """
        if cancel_check and cancel_check():
            raise DownloadCancelledError()

        temp_path = f"{save_path}.part"
        have = os.path.getsize(temp_path) if os.path.isfile(temp_path) else 0

        headers = {"Range": f"bytes={have}-"} if have > 0 else {}
        r = self._open_stream(url, headers)

        # Xử lý 416 Range Not Satisfiable (file dở dang đã đủ kích thước hoặc lỗi Range)
        if r.status_code == 416:
            r.close()
            if self._verify_file_digest(temp_path, expected_digest, expected_digest_sha256):
                os.replace(temp_path, save_path)
                if on_progress:
                    sz = os.path.getsize(save_path)
                    on_progress(sz, sz)
                return
            # File .part bị lỗi: xóa và bắt đầu lại từ đầu
            try:
                os.remove(temp_path)
            except OSError:
                pass
            have = 0
            headers.pop("Range", None)
            r = self._open_stream(url, headers)

        try:
            r.raise_for_status()

            is_partial = (r.status_code == 206 and have > 0)
            if is_partial:
                mode = "ab"
                remaining = int(r.headers.get("content-length") or 0)
                total = have + remaining if remaining > 0 else expected_size
            else:
                have = 0
                mode = "wb"
                header_total = int(r.headers.get("content-length") or 0)
                total = header_total if header_total > 0 else expected_size

            hasher, target_exp, algo = self._select_hasher(
                expected_digest, expected_digest_sha256
            )

            # Nếu resume: đọc các byte đã có sẵn trên đĩa vào hasher
            if is_partial and hasher is not None:
                with open(temp_path, "rb") as pf:
                    while chunk := pf.read(HASH_CHUNK_SIZE):
                        hasher.update(chunk)

            downloaded = have
            if on_progress:
                on_progress(downloaded, total)

            with open(temp_path, mode, buffering=DOWNLOAD_CHUNK_SIZE) as f:
                for chunk in r.iter_content(chunk_size=DOWNLOAD_CHUNK_SIZE):
                    if cancel_check and cancel_check():
                        raise DownloadCancelledError()
                    if chunk:
                        f.write(chunk)
                        if hasher is not None:
                            hasher.update(chunk)
                        downloaded += len(chunk)
                        if on_progress:
                            on_progress(downloaded, total)
                f.flush()
        finally:
            r.close()

        if cancel_check and cancel_check():
            raise DownloadCancelledError()

        # 1. Kiểm tra đứt luồng (Truncated stream)
        if total > 0 and downloaded < total:
            raise IOError(
                f"Incomplete download: received {downloaded} of {total} bytes"
            )

        # 2. Kiểm tra toàn vẹn (ưu tiên SHA-256, tự động fallback sang SHA-1)
        if hasher is not None:
            ok, act_b64 = self._digest_matches(hasher, target_exp)
            if not ok:
                try:
                    os.remove(temp_path)
                except OSError:
                    pass
                raise IOError(
                    f"{algo} integrity check failed (expected {target_exp}, got {act_b64})"
                )

        # 3. Đổi tên nguyên tử từ .part sang file đích
        os.replace(temp_path, save_path)

    # ───────────────────────────────────────────────────────────────────────
    # Helpers
    # ───────────────────────────────────────────────────────────────────────
    @staticmethod
    def _extract_product_id(raw: str) -> str:
        """Trích xuất Product ID 12 ký tự an toàn (tránh bắt nhầm tên miền/từ dài trong URL)."""
        raw = raw.strip()
        if _RE_PID_EXACT.fullmatch(raw):
            return raw.upper()

        for pat in (_RE_PID_DETAIL, _RE_PID_PARAM, _RE_PID_SLASH, _RE_PID_STORE9):
            m = pat.search(raw)
            if m:
                return m.group(1).upper()

        # Nếu là URL thì bỏ phần scheme + domain trước khi quét từ 12 ký tự
        search_target = _RE_URL_ORIGIN.sub("", raw)
        m = _RE_PID_WORD.search(search_target)
        if m:
            return m.group(1).upper()

        return raw.upper()


# ═══════════════════════════════════════════════════════════════════════════════
# Package Extraction Helper
# ═══════════════════════════════════════════════════════════════════════════════
def extract_package(
    package_path: str,
    target_dir: Optional[str] = None,
    progress_callback: Optional[callable] = None,
    cancel_check: Optional[callable] = None,
) -> str:
    """
    Giải nén file gói cài đặt (.msix, .appx, .msixbundle, .appxbundle) ra thư mục con.
    Sử dụng zipfile chuẩn, kiểm tra dung lượng ổ đĩa trống và báo cáo tiến trình.
    """
    p = os.path.abspath(os.path.normpath(package_path))
    if not os.path.isfile(p):
        raise StoreError("err_extract", msg=f"File not found: {p}")

    if not target_dir:
        base, _ = os.path.splitext(p)
        target_dir = base

    target_dir = os.path.abspath(os.path.normpath(target_dir))

    try:
        with zipfile.ZipFile(p, "r") as zf:
            infolist = zf.infolist()
            total_uncompressed = sum(m.file_size for m in infolist)

            os.makedirs(target_dir, exist_ok=True)
            free_bytes = shutil.disk_usage(target_dir).free
            if free_bytes < total_uncompressed:
                needed_mb = total_uncompressed / (1024 * 1024)
                free_mb = free_bytes / (1024 * 1024)
                raise StoreError(
                    "err_extract",
                    msg=f"Not enough disk space: {needed_mb:.1f} MB needed, but only {free_mb:.1f} MB available."
                )

            done = 0
            for member in infolist:
                if cancel_check and cancel_check():
                    raise DownloadCancelledError()
                zf.extract(member, target_dir)
                done += member.file_size
                if progress_callback:
                    progress_callback(done, total_uncompressed)
    except zipfile.BadZipFile as e:
        raise StoreError("err_extract", msg=f"Not a valid zip/package archive: {os.path.basename(p)}") from e
    except Exception as e:
        if isinstance(e, (StoreError, DownloadCancelledError)):
            raise
        raise StoreError("err_extract", msg=str(e)) from e

    return target_dir
