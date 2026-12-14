"""Compact JSON shared by the analyzer and its native worker."""

import json


def encode_json(value):
    return json.dumps(value, ensure_ascii=False, separators=(',', ':'), allow_nan=False)
