#!/usr/bin/env python3
"""SkyAI local LoRA trainer. Offline. Emits JSON lines for the Training tab."""
import argparse
import json
import os
import sys
import traceback

os.environ.setdefault("HF_HUB_OFFLINE", "1")
os.environ.setdefault("TRANSFORMERS_OFFLINE", "1")
os.environ.setdefault("HF_DATASETS_OFFLINE", "1")
os.environ.setdefault("WANDB_DISABLED", "true")
os.environ.setdefault("DO_NOT_TRACK", "1")
os.environ.setdefault("HF_HUB_DISABLE_TELEMETRY", "1")
os.environ["USE_HUB_KERNELS"] = "NO"  # transformers 5 otherwise fetches hub kernels, which breaks offline runs


def emit(event, **kw):
    kw["event"] = event
    print(json.dumps(kw), flush=True)


def load_examples(path):
    rows = []
    with open(path, encoding="utf-8") as f:
        for i, line in enumerate(f, 1):
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            msgs = obj.get("messages")
            if not isinstance(msgs, list) or not msgs:
                raise ValueError(f"Line {i}: missing messages")
            rows.append(msgs)
    if not rows:
        raise ValueError("Dataset is empty.")
    return rows


def find_converter(root):
    candidates = []
    build = os.path.join(root, "build")
    for dirpath, dirnames, filenames in os.walk(build):
        if "convert_lora_to_gguf.py" in filenames:
            candidates.append(os.path.join(dirpath, "convert_lora_to_gguf.py"))
        # don't descend forever
        if dirpath.count(os.sep) - build.count(os.sep) > 4:
            dirnames[:] = []
    return candidates[0] if candidates else ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", required=True)
    ap.add_argument("--cancel-file", default="")
    args = ap.parse_args()
    cfg = json.load(open(args.config, encoding="utf-8"))
    root = cfg["root"]

    import torch
    from transformers import AutoModelForCausalLM, AutoTokenizer, Trainer, TrainingArguments, TrainerCallback
    from peft import LoraConfig, get_peft_model, prepare_model_for_kbit_training

    if not torch.cuda.is_available():
        emit("error", message="CUDA GPU not available to PyTorch.")
        return 2

    weights = cfg["weights_dir"]
    if not os.path.isfile(os.path.join(weights, "config.json")):
        emit("error", message="Weights folder has no config.json.")
        return 2
    bad = [f for f in os.listdir(weights) if f.lower().endswith((".bin", ".pt", ".pth", ".pkl"))]
    if not any(f.endswith(".safetensors") for f in os.listdir(weights)):
        emit("error", message="Weights folder has no .safetensors file.")
        return 2

    tok = AutoTokenizer.from_pretrained(weights, local_files_only=True, trust_remote_code=False)
    if tok.pad_token is None:
        tok.pad_token = tok.eos_token

    qlora = bool(cfg.get("qlora", True))
    kwargs = dict(local_files_only=True, trust_remote_code=False, torch_dtype=torch.float16, use_kernels=False)
    if qlora:
        from transformers import BitsAndBytesConfig
        kwargs["quantization_config"] = BitsAndBytesConfig(
            load_in_4bit=True, bnb_4bit_quant_type="nf4", bnb_4bit_use_double_quant=True,
            bnb_4bit_compute_dtype=torch.float16)
        kwargs["device_map"] = {"": 0}
    model = AutoModelForCausalLM.from_pretrained(weights, **kwargs)
    if not qlora:
        model = model.to("cuda")
    model.config.use_cache = False
    if qlora:
        model = prepare_model_for_kbit_training(model, use_gradient_checkpointing=True)
    else:
        model.gradient_checkpointing_enable()

    lcfg = LoraConfig(
        r=int(cfg.get("rank", 16)), lora_alpha=int(cfg.get("alpha", 32)),
        lora_dropout=float(cfg.get("dropout", 0.05)), bias="none", task_type="CAUSAL_LM",
        target_modules=["q_proj", "k_proj", "v_proj", "o_proj", "gate_proj", "up_proj", "down_proj"])
    model = get_peft_model(model, lcfg)

    seq = int(cfg.get("seq_len", 512))
    examples = []
    for msgs in load_examples(cfg["dataset"]):
        # Train on assistant tokens only.
        full = tok.apply_chat_template(msgs, tokenize=False, add_generation_prompt=False, enable_thinking=False)
        prompt_msgs = msgs[:-1] if msgs[-1].get("role") == "assistant" else msgs
        prompt = tok.apply_chat_template(prompt_msgs, tokenize=False, add_generation_prompt=True, enable_thinking=False)
        ids = tok(full, add_special_tokens=False, truncation=True, max_length=seq)["input_ids"]
        plen = len(tok(prompt, add_special_tokens=False, truncation=True, max_length=seq)["input_ids"])
        labels = [-100] * min(plen, len(ids)) + ids[min(plen, len(ids)):]
        if all(x == -100 for x in labels):
            continue
        examples.append({"input_ids": ids, "labels": labels, "attention_mask": [1] * len(ids)})
    if not examples:
        emit("error", message="No trainable examples (assistant replies were truncated away).")
        return 2

    class DS(torch.utils.data.Dataset):
        def __len__(self):
            return len(examples)
        def __getitem__(self, i):
            return examples[i]

    def collate(batch):
        m = max(len(b["input_ids"]) for b in batch)
        pad = tok.pad_token_id
        out = {"input_ids": [], "labels": [], "attention_mask": []}
        for b in batch:
            n = m - len(b["input_ids"])
            out["input_ids"].append(b["input_ids"] + [pad] * n)
            out["labels"].append(b["labels"] + [-100] * n)
            out["attention_mask"].append(b["attention_mask"] + [0] * n)
        return {k: torch.tensor(v) for k, v in out.items()}

    cancel = args.cancel_file
    stopped = {"v": False}

    class CB(TrainerCallback):
        def on_train_begin(self, a, state, control, **kw):
            emit("start", total_steps=state.max_steps)
        def on_log(self, a, state, control, logs=None, **kw):
            if logs and "loss" in logs:
                used = torch.cuda.memory_reserved() / 2**20
                total = torch.cuda.get_device_properties(0).total_memory / 2**20
                emit("step", step=state.global_step, total_steps=state.max_steps,
                     epoch=round(state.epoch or 0, 3), loss=float(logs["loss"]),
                     vram_used_mib=round(used), vram_total_mib=round(total))
        def on_step_end(self, a, state, control, **kw):
            if cancel and os.path.exists(cancel):
                stopped["v"] = True
                control.should_training_stop = True
            return control

    out_dir = os.path.join(root, "training", "output", cfg.get("output_name", "lora"))
    os.makedirs(out_dir, exist_ok=True)
    max_steps = int(cfg.get("max_steps", 0) or 0)
    targs = TrainingArguments(
        output_dir=out_dir,
        per_device_train_batch_size=int(cfg.get("batch", 1)),
        gradient_accumulation_steps=int(cfg.get("grad_accum", 8)),
        num_train_epochs=float(cfg.get("epochs", 1)),
        max_steps=max_steps if max_steps > 0 else -1,
        learning_rate=float(cfg.get("lr", 2e-4)),
        fp16=True,
        bf16=False,
        logging_steps=1,
        save_strategy="no",
        report_to=[],
        optim="paged_adamw_8bit" if qlora else "adamw_torch",
        gradient_checkpointing=True,
        seed=int(cfg.get("seed", 42)),
        remove_unused_columns=False,
        dataloader_pin_memory=False,
    )
    trainer = Trainer(model=model, args=targs, train_dataset=DS(), data_collator=collate, callbacks=[CB()])
    trainer.train()

    if stopped["v"]:
        emit("end", status="stopped")
        return 0

    adapter_dir = os.path.join(out_dir, "adapter")
    model.save_pretrained(adapter_dir)
    tok.save_pretrained(adapter_dir)
    emit("log", message="Adapter saved. Converting to GGUF...")

    conv = find_converter(root)
    if not conv:
        emit("error", message="convert_lora_to_gguf.py not found. Build SkyAI once so llama.cpp sources are present.")
        return 2
    name = cfg.get("output_name", "lora")
    safe = "".join(c if c.isalnum() or c in "-_" else "_" for c in name) or "lora"
    dest_dir = os.path.join(root, "models", "loras")
    os.makedirs(dest_dir, exist_ok=True)
    dest = os.path.join(dest_dir, safe + ".gguf")
    import subprocess
    cmd = [sys.executable, conv, adapter_dir, "--base", weights, "--outfile", dest, "--outtype", "f16"]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0 or not os.path.isfile(dest):
        tail = (proc.stderr or proc.stdout or "")[-800:]
        emit("error", message="GGUF export failed: " + tail)
        return 2
    emit("export", path=dest)
    emit("end", status="done")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        emit("error", message=str(e))
        traceback.print_exc()
        sys.exit(2)
