"""Offline reference only. Requires CPU torch 2.8.0 and transformers 4.57.6."""

import json
from pathlib import Path

import torch
from tokenizers import Tokenizer
from transformers import (
    BertConfig,
    BertForSequenceClassification,
    RobertaConfig,
    RobertaForSequenceClassification,
    XLMRobertaConfig,
    XLMRobertaForSequenceClassification,
)

root = Path(__file__).resolve().parents[1] / "native/tests/fixtures/page-models"
torch.set_num_threads(1)
torch.manual_seed(37)
tokenizer = Tokenizer.from_file(str(root / "tokenizer.json"))
tokenizer.no_truncation()
pairs = [tokenizer.encode("port", p) for p in ("ＰＯＲＴs", "port")]
for config, classifier, dtype in (
    (BertConfig, BertForSequenceClassification, torch.float32),
    (RobertaConfig, RobertaForSequenceClassification, torch.float16),
    (XLMRobertaConfig, XLMRobertaForSequenceClassification, torch.bfloat16),
):
    params = config(
        vocab_size=12,
        num_labels=1,
        hidden_size=8,
        intermediate_size=11,
        num_attention_heads=2,
        num_hidden_layers=2,
        initializer_range=0.25,
        type_vocab_size=2,
        pad_token_id=0,
        max_position_embeddings=512,
    )
    folder = root / params.model_type
    classifier(params).to(dtype).save_pretrained(folder, safe_serialization=True)
    model = classifier.from_pretrained(folder, local_files_only=True, use_safetensors=True)
    model.eval()
    with torch.inference_mode():
        logits = [
            model(
                input_ids=torch.tensor([pair.ids]),
                token_type_ids=torch.tensor([pair.type_ids]),
            ).logits.item()
            for pair in pairs
        ]
    (folder / "expected.json").write_text(json.dumps(logits) + "\n")
    print(folder.name, logits)
