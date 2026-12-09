#!/usr/bin/env python3
"""Gera um inventário da pasta extraída de um jogo de PS4."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import struct
import sys

BOOT_PATHS = (
    "eboot.bin",
    "sce_sys/param.sfo",
    "sce_module/libc.prx",
    "sce_module/libSceFios2.prx",
    "sce_module/libSceNpToolkit.prx",
    "commandline.txt",
    "pkg_settings.set",
    "asset_archive/toc",
    "asset_archive/dag",
    "sce_discmap.plt",
)
ELDEN_RING_BOOT_PATHS = (
    "eboot.bin",
    "sce_sys/param.sfo",
    "sce_module/libc.prx",
    "sce_module/libSceFios2.prx",
    "sce_module/libSceNpCppWebApi.prx",
)
EXECUTABLE_EXTENSIONS = {".elf", ".self", ".prx", ".sprx"}
SFO_FIELDS = {"TITLE", "TITLE_ID", "CONTENT_ID", "APP_VER", "VERSION"}
SFO_PATH = "sce_sys/param.sfo"
CHUNK_SIZE = 1024 * 1024


def read_sfo(path):
    with path.open("rb") as source:
        data = source.read(CHUNK_SIZE + 1)
    if len(data) > CHUNK_SIZE or len(data) < 20:
        raise ValueError("tamanho inesperado de param.sfo")

    magic, _, keys, values, count = struct.unpack_from("<4s4I", data)
    if magic != b"\0PSF" or not 20 + count * 16 <= keys <= values <= len(data):
        raise ValueError("cabeçalho inválido de param.sfo")

    metadata = {}
    for index in range(count):
        key_offset, fmt, length, capacity, value_offset = struct.unpack_from(
            "<HHIII", data, 20 + index * 16
        )
        start = keys + key_offset
        end = data.find(b"\0", start, values)
        offset = values + value_offset
        if end < 0 or length > capacity or offset + length > len(data):
            raise ValueError("entrada fora dos limites de param.sfo")
        key = data[start:end].decode("ascii", errors="replace")
        if key in SFO_FIELDS and fmt in (0x0004, 0x0204):
            metadata[key] = data[offset:offset + length].split(b"\0", 1)[0].decode(
                "utf-8", errors="replace"
            )
    return metadata


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        first_chunk = source.read(CHUNK_SIZE)
        digest.update(first_chunk)
        for chunk in iter(lambda: source.read(CHUNK_SIZE), b""):
            digest.update(chunk)
    formats = {b"\x4f\x15\x3d\x1d": "PS4 SELF", b"\x7fELF": "ELF"}
    return digest.hexdigest(), formats.get(first_chunk[:4], "desconhecido")


def inventory(root, output=None, reference_paths=BOOT_PATHS):
    files = []
    errors = []
    skipped_links = []
    metadata = {}

    def walk_error(error):
        relative = Path(error.filename).relative_to(root).as_posix()
        errors.append({"caminho": relative, "erro": error.strerror})

    for folder, directories, names in os.walk(root, onerror=walk_error):
        directory = Path(folder)
        for name in directories[:]:
            path = directory / name
            if path.is_symlink():
                directories.remove(name)
                skipped_links.append(path.relative_to(root).as_posix())

        for name in names:
            path = directory / name
            if path == output:
                continue
            relative = path.relative_to(root).as_posix()
            try:
                info = path.lstat()
                if stat.S_ISLNK(info.st_mode):
                    skipped_links.append(relative)
                    continue
                if not stat.S_ISREG(info.st_mode):
                    continue
                entry = {"caminho": relative, "bytes": info.st_size}
                files.append(entry)
                is_executable = name.lower() == "eboot.bin" or path.suffix.lower() in EXECUTABLE_EXTENSIONS
                if is_executable or relative == SFO_PATH:
                    entry["sha256"], file_format = fingerprint(path)
                    if is_executable:
                        entry["formato"] = file_format
                if relative == SFO_PATH:
                    metadata = read_sfo(path)
            except (OSError, ValueError) as error:
                reason = (error.strerror or str(error)) if isinstance(error, OSError) else str(error)
                errors.append({"caminho": relative, "erro": reason})

    files.sort(key=lambda item: item["caminho"])
    present = {item["caminho"] for item in files}
    return {
        "versao_manifesto": 1,
        "metadados": metadata,
        "arquivos_de_referencia": {name: name in present for name in reference_paths},
        "total_arquivos": len(files),
        "total_bytes": sum(item["bytes"] for item in files),
        "arquivos": files,
        "links_ignorados": sorted(skipped_links),
        "erros": sorted(errors, key=lambda item: item["caminho"]),
    }


def inspect_imports(root, report, read_module):
    modules = []
    for entry in report["arquivos"]:
        relative = Path(entry["caminho"])
        if relative.as_posix() != "eboot.bin" and not (
            relative.parts[0] == "sce_module" and relative.suffix.lower() in {".prx", ".sprx"}
        ):
            continue
        try:
            binary = read_module(root / relative)
            imports = set()
            for symbol in binary["symbols"]:
                identity = symbol["identity"]
                if not symbol["section"] and identity:
                    nid, (library, _), (module, _) = identity
                    imports.add((library, module, nid))
            modules.append({
                "caminho": relative.as_posix(),
                "imports": [
                    {"biblioteca": library, "modulo": module, "nid": nid}
                    for library, module, nid in sorted(imports)
                ],
            })
        except OSError as error:
            modules.append({"caminho": relative.as_posix(), "erro": error.strerror})
        except (ValueError, KeyError, StopIteration, struct.error) as error:
            modules.append({"caminho": relative.as_posix(), "erro": str(error) or type(error).__name__})
    return modules


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog="Aponte para a pasta extraída que contém eboot.bin. A saída contém apenas metadados.",
    )
    parser.add_argument("pasta", type=Path, help="pasta extraída do jogo")
    parser.add_argument("-o", "--saida", type=Path, help="arquivo JSON de saída (padrão: terminal)")
    parser.add_argument(
        "--jogo", choices=("spiderman", "elden-ring"), default="spiderman",
        help="seleciona os arquivos de referência do port",
    )
    parser.add_argument(
        "--imports", action="store_true",
        help="inspeciona imports do eboot e dos módulos usando o código-fonte da base",
    )
    args = parser.parse_args()
    root = args.pasta.expanduser().resolve()
    if not root.is_dir():
        parser.error(f"pasta inacessível ou inexistente: {args.pasta}")
    output = args.saida.expanduser().resolve() if args.saida else None

    reference_paths = ELDEN_RING_BOOT_PATHS if args.jogo == "elden-ring" else BOOT_PATHS
    report = inventory(root, output, reference_paths)
    if args.imports:
        try:
            from link_modules import module
        except ModuleNotFoundError:
            parser.error("--imports precisa de scripts/link_modules.py da base. Use sem --imports no Termux.")
        report["modulos_analisados"] = inspect_imports(root, report, module)
    if not report["arquivos_de_referencia"]["eboot.bin"]:
        print("Aviso: eboot.bin ausente na raiz selecionada. Confira o caminho.", file=sys.stderr)
    if report["erros"]:
        print("Aviso: houve erros de leitura. Veja o campo 'erros' do JSON.", file=sys.stderr)

    payload = json.dumps(report, ensure_ascii=True, indent=2) + "\n"
    if output is None:
        sys.stdout.write(payload)
    else:
        try:
            with output.open("x", encoding="utf-8") as stream:
                stream.write(payload)
        except OSError as error:
            parser.exit(1, f"Não foi possível salvar {args.saida}: {error.strerror}.\n")
        print(f"{report['total_arquivos']} arquivos listados em {args.saida}")
    return 1 if report["erros"] else 0


if __name__ == "__main__":
    sys.exit(main())
