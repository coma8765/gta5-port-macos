"""A failed send selects the offline fallback without publishing a response."""
import sys
from native_service_fixture import run_guest


if __name__ == "__main__":
    info, report = run_guest(sys.argv[1], sys.argv[2], "pathless-offline")
    assert info["service_count"] == 24
    assert report["current"]["args"] == [85, 42, 65, 99, 123, 1000]
    history = report["history"]
    http = ["1e2BNwI-XzE", "0a2TBNfE3BU", "yuO2H2Uvnos", "aCYPMSUIaP8", "P5pdoykPYTk"]
    calls = [event for event in history if event["nid"] in http]
    assert [event["nid"] for event in calls] == http
    assert all(event["args"][0] == 4 and event["result"] == 0x80431063 for event in calls)
    signaling = ["ysmw6J-P8Ak", "GtuZGmN-tKw", "r8mVMwlafF8", "Z9Q9LzQDXf0", "CqJuNXo5yiM"]
    calls = [event for event in history if event["nid"] in signaling]
    assert [event["nid"] for event in calls] == signaling
    assert [event["result"] for event in calls] == [0, 0, 0x80552D06, 0, 0]
    assert calls[2]["args"][0] == calls[3]["args"][0] == 1000
