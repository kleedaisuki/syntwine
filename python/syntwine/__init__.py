"""Typed, lazy document assembly on the native Syntwine engine."""

from os import path as _path

from . import _syntwine_native as _native
from ._syntwine_native import (
    JSON,
    MD,
    TOML,
    XML,
    Budget,
    BudgetExceeded,
    BuildOptions,
    CycleError,
    DecodeError,
    Document,
    EncodingError,
    EvaluationLimit,
    Generated,
    Literal,
    MarkdownValue,
    Operation,
    OperationConflict,
    OperationError,
    ParseError,
    SerializationError,
    Source,
    SourceError,
    SyntwineError,
    Text,
    TypeMismatch,
    Usage,
    XMLValue,
    operation,
    ops,
)
lazy from . import telemetry as telemetry
lazy from . import typing as typing
lazy from .typing import JSONValue, TOMLTable, TOMLValue

_native._set_tokenizer_data_dir(
    _path.join(_path.dirname(_native.__file__), "tokenizer")
)

__all__ = [
    "JSON",
    "MD",
    "TOML",
    "XML",
    "Budget",
    "BudgetExceeded",
    "BuildOptions",
    "CycleError",
    "DecodeError",
    "Document",
    "EncodingError",
    "EvaluationLimit",
    "Generated",
    "JSONValue",
    "Literal",
    "MarkdownValue",
    "Operation",
    "OperationConflict",
    "OperationError",
    "ParseError",
    "SerializationError",
    "Source",
    "SourceError",
    "SyntwineError",
    "TOMLTable",
    "TOMLValue",
    "Text",
    "TypeMismatch",
    "Usage",
    "XMLValue",
    "operation",
    "ops",
    "telemetry",
]
