"""Loopback checks for the standalone HTTP service and native scraper."""

import csv
import gzip
import json
import subprocess
import threading
from pathlib import Path

import pytest
from fakeredis import TcpFakeServer
from icalendar import Calendar

from scripts.benchmark_native_api import start_server

BUILD = Path(__file__).resolve().parents[1] / "build" / "service" / "service"
pytestmark = pytest.mark.skipif(
    not (BUILD / "njit_schedule_api").is_file(), reason="Standalone C++ service has not been built"
)


@pytest.fixture
def sample_catalog(tmp_path):
    (tmp_path / "subjects.csv").write_text(
        "Term,Course,Title,Section,CRN,Days,Times,Location,Status,Credits\n"
        '202710,CS 100,"Computing, Intro",001,10001,MR,10:00 AM - 11:20 AM,CKB 204,Open,3\n'
        "202710,MATH 111,Calculus,H01,10002,TF,1:00 PM - 2:20 PM,CKB 210,Open,4\n"
    )
    return tmp_path


def test_native_http_public_contract(sample_catalog):
    with start_server(
        [str(BUILD / "njit_schedule_api")],
        sample_catalog,
        {
            "ANTHROPIC_API_KEY": "",
            "RELOAD_SECRET": "fixture-secret",
            "ALLOWED_ORIGINS": "http://example.test",
        },
    ) as (client, _):
        assert client.get("/").json()["runtime"] == "cpp"
        assert client.get("/ready").json() == {"ready": True}
        index = client.get("/catalog/courses")
        assert index.json()["term"] == "202710"
        assert index.json()["total"] == 2
        assert "/solve" in client.get("/openapi.json").json()["paths"]
        assert (
            client.get(
                "/catalog/courses", headers={"If-None-Match": index.headers["ETag"]}
            ).status_code
            == 304
        )
        assert (
            client.get("/catalog/subjects/CS").json()["courses"][0]["sections"][0]["crn"] == "10001"
        )

        request = {
            "required_course_keys": ["CS 100", "MATH 111"],
            "term": "202710",
            "max_results": 50,
        }
        first = client.post("/solve", json=request)
        assert first.headers["X-Schedule-Cache"] == "MISS"
        assert first.json()["engine"] == "native"
        assert first.json()["search_complete"] and first.json()["count"] == 1
        assert client.post("/solve", json=request).headers["X-Schedule-Cache"] == "HIT"
        assert client.post("/solve", json={**request, "term": "202690"}).status_code == 409
        assert (
            client.options("/solve", headers={"Origin": "http://example.test"}).headers[
                "Access-Control-Allow-Origin"
            ]
            == "http://example.test"
        )

        schedule = first.json()["schedules"][0]
        exported = client.post("/export/csv", json=schedule)
        assert exported.status_code == 200
        assert len(list(csv.DictReader(exported.text.splitlines()))) == 4
        calendar = Calendar.from_ical(client.post("/export/ics", json=schedule).content)
        assert len(calendar.walk("VEVENT")) == 4
        token = client.post("/share", json=schedule).json()["id"]
        assert client.get("/share/" + token).json()["total_credits"] == 7
        assert (
            client.post("/ai/parse-schedule", json={"prompt": "I need CS 100"}).status_code == 503
        )
        assert client.post("/reload").status_code == 401

        upload = (
            "Term,Course,Title,CRN,Days,Times,Credits\n"
            "202710,CS 200,Algorithms,10003,M,2:00 PM - 3:00 PM,3\n"
            "202710,CS 200,Algorithms,10003,W,2:00 PM - 3:00 PM,3\n"
        )
        imported = client.post("/ingest/csv", files={"file": ("upload.csv", upload, "text/csv")})
        assert imported.json()["new_offerings"] == 2
        assert imported.json()["added_to_catalog"] == 1
        added = client.post("/solve", json={"required_course_keys": ["CS 200"]}).json()
        assert len(added["schedules"][0]["offerings"][0]["meetings"]) == 2


def test_native_http_honors_shared_redis_limits(sample_catalog):
    redis = TcpFakeServer(("127.0.0.1", 0))
    redis.daemon_threads = True
    thread = threading.Thread(target=redis.serve_forever, daemon=True)
    thread.start()
    try:
        with start_server(
            [str(BUILD / "njit_schedule_api")],
            sample_catalog,
            {
                "REDIS_URL": f"redis://127.0.0.1:{redis.server_address[1]}/0",
                "SOLVE_RATE_LIMIT_PER_MINUTE": "1",
            },
        ) as (client, _):
            assert client.get("/").json()["rate_limiting"] == {"backend": "redis", "healthy": True}
            assert (
                client.post("/solve", json={"required_course_keys": ["CS 100"]}).status_code == 200
            )
            rejected = client.post("/solve", json={"required_course_keys": ["CS 100"]})
            assert rejected.status_code == 429
            assert int(rejected.headers["Retry-After"]) >= 1
            assert client.get("/ai/usage").json()["storage_backend"] == "redis"
    finally:
        redis.shutdown()
        redis.server_close()
        thread.join()


def test_native_scraper_publishes_checked_csv_and_assets(tmp_path):
    fixture = tmp_path / "banner.json"
    fixture.write_text(
        json.dumps(
            [
                {
                    "term": "202710",
                    "courseReferenceNumber": "10001",
                    "subject": "CS",
                    "courseNumber": "100",
                    "sequenceNumber": "002",
                    "courseTitle": "Computing &amp; Science",
                    "openSection": True,
                    "maximumEnrollment": 60,
                    "enrollment": 0,
                    "creditHourLow": 3,
                    "faculty": [{"displayName": "Test, Professor"}],
                    "meetingsFaculty": [
                        {
                            "meetingTime": {
                                "monday": True,
                                "beginTime": "1000",
                                "endTime": "1120",
                                "room": "204",
                            }
                        },
                        {"meetingTime": {"tuesday": True, "beginTime": "1200", "endTime": "1250"}},
                    ],
                }
            ]
        )
    )
    catalog = tmp_path / "catalog"
    assets = tmp_path / "assets"
    command = [
        str(BUILD / "njit_catalog_scraper"),
        "--term",
        "202710",
        "--catalog-dir",
        str(catalog),
        "--input-json",
        str(fixture),
        "--assets-dir",
        str(assets),
    ]
    subprocess.run(command, check=True)
    rows = list(
        csv.DictReader(
            gzip.decompress((assets / "catalog.csv.gz").read_bytes()).decode().splitlines()
        )
    )
    assert [row["Days"] for row in rows] == ["M", "T"]
    assert rows[0]["Title"] == "Computing & Science"
    assert rows[0]["Section"] == "002"
    original = (assets / "index.json").read_bytes()
    assert json.loads(original)["term"] == "202710"
    (catalog / "Course_Schedule_202710_OLD_Registration.csv").write_text(
        "Term,Course,Title,Section,CRN,Days,Times,Credits\n"
        "202710,OLD 100,Archived,003,20001,W,2:00 PM - 3:00 PM,3\n"
    )
    subprocess.run([*command, "--keep-archive"], check=True)
    assert json.loads((assets / "index.json").read_bytes())["total"] == 2
    original = (assets / "index.json").read_bytes()
    fixture.write_text("[]")
    assert subprocess.run(command, check=False).returncode != 0
    assert (assets / "index.json").read_bytes() == original
