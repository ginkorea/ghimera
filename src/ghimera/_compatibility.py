"""Recorded names used by existing installations and archived research."""

import json
import os
import sys
from collections.abc import Callable
from functools import wraps
from importlib import import_module
from importlib.machinery import ModuleSpec
from types import ModuleType
from typing import TYPE_CHECKING, Any, Literal, ParamSpec, TypedDict, TypeVar


class _Contracts(TypedDict):
    modules: dict[str, str]
    names: dict[str, str]
    index_name: str
    index_credential: str
    index_binding: str
    index_evidence: str
    listing_contracts: list[str]
    grounding_endpoint: str
    grounding_redirect: str
    grounding_key: str
    grounding_tool: str
    card_title: str


with open(os.path.join(os.path.dirname(__file__), "compatibility.json"), "rb") as _data:
    contracts: _Contracts = json.load(_data)

# The runtime model schema must include the exact literal for validation and replay.
if TYPE_CHECKING:
    IndexSchema = str
    ObservationSchema = str
else:
    IndexSchema = Literal[contracts["index_binding"]]
    ObservationSchema = Literal[contracts["index_evidence"]]


class _ImportAlias(ModuleType):
    """Resolve old imports without loading the research stack at package startup."""

    def __init__(self, name: str, target: str) -> None:
        super().__init__(name)
        self.__spec__ = ModuleSpec(name, loader=None)
        self.__package__ = __package__
        self._target = target

    def __getattr__(self, name: str) -> Any:
        if name == "__all__":
            previous = {value: key for key, value in contracts["names"].items()}
            return [
                previous.get(field, field)
                for field in vars(import_module(self._target))
                if not field.startswith("_")
            ]
        if name.startswith("__"):
            raise AttributeError(name)
        return getattr(import_module(self._target), contracts["names"].get(name, name))


def install_aliases(package: str) -> None:
    for previous, current in contracts["modules"].items():
        name = f"{package}.{previous}"
        alias = sys.modules.setdefault(name, _ImportAlias(name, f"{package}.{current}"))
        setattr(sys.modules[package], previous, alias)


_P = ParamSpec("_P")
_R = TypeVar("_R")


def accept_index_keyword(function: Callable[_P, _R]) -> Callable[_P, _R]:
    @wraps(function)
    def compatible(*args: _P.args, **kwargs: _P.kwargs) -> _R:
        previous = contracts["index_credential"]
        if previous in kwargs:
            if "index_credential" in kwargs:
                raise TypeError("Supply the index credential once")
            kwargs["index_credential"] = kwargs.pop(previous)
        return function(*args, **kwargs)

    return compatible
