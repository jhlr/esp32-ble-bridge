from __future__ import annotations

import pytest

from ble_bridge.protocol import LINE_MAX, Frame, StreamDecoder, Text, command_line


def test_frames_and_utf8_survive_any_packet_split() -> None:
    stream = 'olá\x1e{"t":"done","id":1}\nfim é\n'.encode()
    for cut in range(1, len(stream)):
        decoder = StreamDecoder()
        events = decoder.feed(stream[:cut]) + decoder.feed(stream[cut:])
        assert "".join(e.text for e in events if isinstance(e, Text)) == "olá" + "fim é\n"
        assert [e.body for e in events if isinstance(e, Frame)] == [{"t": "done", "id": 1}]


def test_truncated_frame_does_not_swallow_the_next_one() -> None:
    events = StreamDecoder().feed(b'\x1e{"t":"da\x1e{"t":"end"}\n')
    assert events == [Frame({"t": "end"})]


@pytest.mark.parametrize("bad", ["", "a\nb", "a\rb", "#1 stop", "!hello", "x\x1ey", "y" * LINE_MAX])
def test_command_line_rejects_smuggling_and_oversize(bad: str) -> None:
    with pytest.raises(ValueError):
        command_line(bad, 1)
