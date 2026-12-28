"""Hears "Hey Penny" and what is said after it. Everything here happens on this PC."""

import re
import tempfile
from pathlib import Path

import numpy as np
import sherpa_onnx

RATE = 16000
BLOCK = 1600  # a tenth of a second
WINDOW = 2 * RATE  # the stretch in which the name is looked for
MODELS = Path(__file__).resolve().parent / "models"

# How the recogniser may write the name, spoken in many accents.
PENNY = r"(?:p[ea]nn(?:y|ie|ey|i)|punny|pani|peni|pen[ei]y|pa(?:y|i)n(?:e?y|i))"
CERTAIN = re.compile(rf"\b(?:hey|hay|hei|ey|eh|e|ay|hi|okay|ok)[\W_]*{PENNY}\b", re.I)
# "A penny." or "Pay penny," and nothing else, from someone who starts to speak: the name alone.
ALONE = re.compile(rf"^\W*(?!(?:the|any|every|one|per)\b)\w{{1,4}}?[\W_]*{PENNY}\b\W*$", re.I)
ADDRESSED = re.compile(rf"^\W*(?!(?:the|any|every|one|per)\b)\w{{1,4}}?[\W_]*{PENNY}\s*[,!]", re.I)
# Less certain spellings count only when the wake word model has heard it too.
LIKELY = re.compile(rf"\b(?:\w{{1,5}}\W+)?\w{{0,3}}(?:{PENNY}|payne|epinny)\b", re.I)
NAME = re.compile(rf"^.*?(?:\b\w{{1,5}}[\W_]+)?\w{{0,3}}(?:{PENNY}|payne|epinny)\b[\W_]*", re.I | re.S)


def favoured(tokens, words):
    """Files that make the recogniser favour these words, such as names it would not expect."""
    place = Path(tempfile.mkdtemp(prefix="penny-"))
    rows = (line.rstrip("\n").rsplit(" ", 1) for line in tokens.open(encoding="utf-8"))
    (place / "vocabulary").write_text(
        "".join(f"{token}\t-{number}\n" for token, number in rows), encoding="utf-8")
    (place / "words").write_text("\n".join(["Hey Penny", "Penny", *words]) + "\n", encoding="utf-8")
    return {
        "decoding_method": "modified_beam_search", "modeling_unit": "bpe",
        "bpe_vocab": str(place / "vocabulary"), "hotwords_file": str(place / "words"),
        "hotwords_score": 1.5,
    }


class Ears:
    def __init__(self, models=MODELS, threads=4, words=()):
        speech, wake = Path(models) / "speech", Path(models) / "wake"
        self.recogniser = sherpa_onnx.OfflineRecognizer.from_transducer(
            encoder=str(speech / "encoder.int8.onnx"), decoder=str(speech / "decoder.int8.onnx"),
            joiner=str(speech / "joiner.int8.onnx"), tokens=str(speech / "tokens.txt"),
            num_threads=threads, model_type="nemo_transducer", **favoured(speech / "tokens.txt", words),
        )
        part = "epoch-13-avg-2-chunk-16-left-64"
        self.spotter = sherpa_onnx.KeywordSpotter(
            tokens=str(wake / "tokens.txt"), encoder=str(wake / f"encoder-{part}.int8.onnx"),
            decoder=str(wake / f"decoder-{part}.onnx"), joiner=str(wake / f"joiner-{part}.int8.onnx"),
            num_threads=1, keywords_file=str(wake / "keywords.txt"),
            keywords_score=3.0, keywords_threshold=0.05,
        )
        config = sherpa_onnx.VadModelConfig()
        config.silero_vad.model = str(Path(models) / "silero_vad.onnx")
        config.silero_vad.min_silence_duration = 0.25
        config.silero_vad.min_speech_duration = 0.1
        config.sample_rate = RATE
        self.vad = sherpa_onnx.VoiceActivityDetector(config, buffer_size_in_seconds=30)
        self.rest()

    def rest(self):
        """Forget everything heard, and wait for the name."""
        self.vad.reset()
        self.spotted = self.spotter.create_stream()
        self.recent = np.zeros(0, np.float32)
        self.since_spotted = self.since_look = 10 ** 9  # in blocks
        self.speaking_for = 0
        self.speaking = self.listening = False

    def listen(self, start=None, wait=6.0):
        """Take down what is said next, without needing the name."""
        self.listening, self.named = True, start is not None
        self.heard = start if self.named else np.zeros(0, np.float32)
        self.quiet, self.wait, self.new = 0.0, wait, self.named

    def words(self, sound):
        stream = self.recogniser.create_stream()
        stream.accept_waveform(RATE, np.concatenate([
            np.zeros(RATE // 5, np.float32), sound, np.zeros(RATE * 3 // 10, np.float32),
        ]))
        self.recogniser.decode_stream(stream)
        # "I T V" is one name
        return re.sub(r"\b(?:[A-Z] )+[A-Z]\b", lambda m: m[0].replace(" ", ""), stream.result.text.strip())

    def feed(self, block):
        """Take a tenth of a second. Returns None, "name", "nothing", or ("said", words)."""
        self.vad.accept_waveform(block)
        speaking = self.vad.is_speech_detected()
        while not self.vad.empty():
            self.vad.pop()
        return (self._take_down if self.listening else self._look)(block, speaking)

    def _look(self, block, speaking):
        self.recent = np.concatenate([self.recent, block])[-WINDOW:]
        self.since_spotted += 1
        self.since_look += 1
        self.spotted.accept_waveform(RATE, block)
        while self.spotter.is_ready(self.spotted):
            self.spotter.decode_stream(self.spotted)
            if self.spotter.get_result(self.spotted):
                self.since_spotted = 0
                self.spotter.reset_stream(self.spotted)
        stopped, self.speaking = self.speaking and not speaking, speaking
        self.speaking_for = self.speaking_for + 1 if speaking or stopped else 0
        if not stopped and not (speaking and self.since_look >= 4):
            return None
        self.since_look = 0
        # From just before they began to speak, if that was not long ago
        began = BLOCK * (self.speaking_for + 6)
        sound = self.recent[-began:]
        text = self.words(sound)
        if not (
            CERTAIN.search(text) or (self.since_spotted <= 15 and LIKELY.search(text))
            or (began <= WINDOW and (ADDRESSED if speaking else ALONE).search(text))
        ):
            return None
        self.listen(self.recent)
        return "name"

    def _take_down(self, block, speaking):
        self.heard = np.concatenate([self.heard, block])
        self.quiet = 0.0 if speaking else self.quiet + BLOCK / RATE
        self.new = self.new or speaking
        too_long = len(self.heard) > 15 * RATE
        if (self.quiet >= 0.7 and self.new) or too_long:
            self.new = False
            text = self.words(self.heard)
            if self.named or CERTAIN.match(text):
                text = NAME.sub("", text, count=1)
            if re.search(r"\w\w|\d", text):
                self.rest()
                return "said", text[:1].upper() + text[1:]
        if too_long or self.quiet >= self.wait:
            self.rest()
            return "nothing"
        return None
