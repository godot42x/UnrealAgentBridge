"""AgentBridge implementation of the Flowwright Unreal extension.

The extension owns its Unreal Editor host driver, warm pool/reaper, provider and
``ue.*`` Action registry together with the AgentBridge adapter/transport used to
talk to the project-local plugin and sidecar. There is no separate middle-layer
package or version: everything here ships as part of AgentBridge.
"""

from __future__ import annotations

__version__ = "0.3.0"
