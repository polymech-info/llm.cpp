Yes — and the timing is good. **A2A (Agent2Agent) is now a versioned open standard**, with v1.0.1 released in May 2026. It's mature enough to influence Tanit's architecture today. [GitHub](https://github.com/a2aproject/A2A/releases?utm_source=chatgpt.com)

There are actually three complementary protocols I'd consider.

## 1. The emerging standards

| Protocol | Purpose | Tanit application |
|---|---|---|
| **A2A** | Agent ↔ Agent | Phone delegates work to desktop, desktop delegates to another node |
| **MCP** | Agent ↔ Tools | Filesystem, cameras, databases, xblox, external tools |
| **AG-UI** | Agent ↔ User interface | Android, desktop, web, live progress, tool execution, interaction |
| **OpenAI-compatible API** | Client ↔ Model | Existing inference and chat compatibility |

A2A and AG-UI are particularly relevant to the event architecture we just discussed.

- [A2A specification](https://a2a-protocol.org/latest/specification/)
- [A2A GitHub](https://github.com/a2aproject/A2A)
- [AG-UI specification](https://docs.ag-ui.com/concepts/events)
- [MCP specification](https://modelcontextprotocol.io/specification/latest)

## 2. How I would position Tanit

```mermaid
flowchart TD
    UI["Desktop / Android / Web"] -->|AG-UI| A["Tanit Agent"]
    A <-->|A2A| B["Remote Tanit Agent"]
    A <-->|A2A| C["Third-party Agent"]
    A -->|MCP| D["External tools"]
    A --> E["Native C++ tools"]
    A -->|OpenAI API| F["Local / Cloud models"]
    A --> G["Internal event dispatcher"]
    G --> H["SQLite"]
    G --> I["IPC"]
    G --> J["Protocol adapters"]
```

Keep your internal C++ execution model. Put standards at the boundaries.

This preserves your existing native tools, pairing, encryption, consent, VFS and local inference implementation.

## 3. What A2A already solves

A2A defines:

- Agent discovery and capability advertisement.
- Long-running tasks.
- Task status and cancellation.
- Streaming progress.
- File and structured artifacts.
- Multi-turn interactions.
- Requests for additional user input.
- Authentication requirements.
- Asynchronous notifications.
- Multiple protocol bindings.

It supports HTTP/REST, JSON-RPC and gRPC. [A2A Protocol](https://a2a-protocol.org/latest/specification/?utm_source=chatgpt.com)

For Tanit, I'd start with **HTTP/REST + SSE**. You already have most of the transport infrastructure.

### Standard HTTP endpoints

| Method | Endpoint | Purpose |
|---|---|---|
| GET | `/.well-known/agent-card.json` | Discover capabilities |
| POST | `/message:send` | Submit work |
| POST | `/message:stream` | Submit and stream |
| GET | `/tasks/{id}` | Retrieve task |
| GET | `/tasks` | List tasks |
| POST | `/tasks/{id}:subscribe` | Subscribe to updates |
| POST | `/tasks/{id}:cancel` | Cancel task |

These are the A2A 1.0 HTTP bindings. [A2A Protocol](https://a2a-protocol.org/latest/specification/?utm_source=chatgpt.com)

## 4. Agent discovery — particularly useful for Tanit

You already have device discovery and pairing.

After discovering a device, retrieve its Agent Card to determine what it can do.

An illustrative capability set:

```json
{
  "name": "Tanit Desktop",
  "description": "Local desktop assistant and media processor",
  "version": "1.0.0",
  "capabilities": {
    "streaming": true,
    "pushNotifications": false
  },
  "skills": [
    {
      "id": "media.transcribe",
      "name": "Transcribe audio",
      "description": "Transcribe audio using local models",
      "tags": ["audio", "whisper"]
    },
    {
      "id": "video.analyze",
      "name": "Analyze video",
      "description": "Detect objects and activity in videos",
      "tags": ["video", "yolo"]
    }
  ]
}
```

This is a partial Agent Card example. A published card must also include the required interface and modality fields.

Each Tanit device could advertise different capabilities.

| Capability | Desktop | Android | Server |
|---|---|---|---|
| Local LLM | ✓ | Optional | ✓ |
| Whisper transcription | ✓ | ✓ | ✓ |
| Camera capture | ✓ | ✓ | — |
| GPU video analysis | ✓ | Limited | ✓ |
| Desktop automation | ✓ | — | — |
| Phone sensors | — | ✓ | — |
| Document processing | ✓ | ✓ | ✓ |
| xblox workflows | ✓ | Optional | ✓ |

This opens the door to capability-based routing across your existing mesh.

A2A handles capability descriptions. Tanit's existing discovery mechanism still finds the devices.

## 5. Mapping to our proposed event system

The mapping is quite natural.

| Tanit internal | A2A |
|---|---|
| `session_id` | `contextId` |
| Delegated run | `Task` |
| External task identifier | `taskId` |
| User request | `Message` |
| `turn.started` | Working task status |
| `tool.progress` | Task status update |
| `artifact.discovered` | Artifact update |
| `consent.requested` | Input required |
| `turn.completed` | Completed |
| `turn.failed` | Failed |
| `turn.cancelled` | Canceled |

A2A supports the following task states.

```cpp
enum class TaskState {
    Unspecified,
    Submitted,
    Working,
    Completed,
    Failed,
    Canceled,
    InputRequired,
    Rejected,
    AuthRequired
};
```

I'd introduce this lifecycle into the agent runtime now, independent of implementing the actual HTTP endpoints.

A single delegated A2A task can contain multiple internal turns, model requests and tool invocations.

## 6. Real Tanit use case

You're on your phone:

> Analyze yesterday's security camera recordings, find people entering the workshop and generate a short compilation.

```mermaid
sequenceDiagram
    participant P as Phone
    participant D as Desktop
    participant V as Video tools
    participant S as SQLite

    P->>D: A2A SendMessage
    D->>S: Persist task
    D-->>P: Task submitted
    D->>V: Analyze recordings
    D-->>P: Working · 12 of 84 videos
    Note over P: Phone disconnects
    V-->>D: Compilation ready
    D->>S: Persist artifacts and completion
    P->>D: GetTask
    D-->>P: Completed with artifacts
```

The desktop continues independently of the phone connection.

That's a particularly good fit for Android background restrictions, long-running inference, video encoding and remote transcription.

## 7. A2A has one important limitation for us

**A2A does not guarantee replay of every missed progress event.**

When subscribing, the server must first provide the current task state. However, the specification explicitly allows status messages to be missed during disconnection. [A2A Protocol](https://a2a-protocol.org/latest/specification/?utm_source=chatgpt.com)

This reinforces the SQLite journal proposal.

We should retain our own durable event stream:

```http
GET /v1/agent/events?session_id=abc&after=142
```

Alongside standard A2A operations:

```http
GET /tasks/abc
POST /tasks/abc:subscribe
```

Third-party clients receive interoperable task semantics. Tanit clients can additionally recover detailed execution history.

## 8. AG-UI deserves a closer look

For the internal event vocabulary we discussed earlier, **AG-UI may actually be the more useful reference**.

It already defines frontend-oriented events for runs, steps, text streaming, tool calls and state synchronization. [Agent User Interaction Protocol](https://docs.ag-ui.com/concepts/events?utm_source=chatgpt.com)

| Proposed Tanit event | AG-UI equivalent |
|---|---|
| `turn.started` | `RUN_STARTED` |
| `turn.completed` | `RUN_FINISHED` |
| `turn.failed` | `RUN_ERROR` |
| `model.delta` | `TEXT_MESSAGE_CONTENT` |
| `tool.started` | `TOOL_CALL_START` |
| Tool arguments | `TOOL_CALL_ARGS` |
| Tool result | `TOOL_CALL_RESULT` |
| `step.started` | `STEP_STARTED` |
| `step.completed` | `STEP_FINISHED` |
| State recovery | `STATE_SNAPSHOT` |
| Incremental state | `STATE_DELTA` |
| Tanit-specific events | `CUSTOM` |

Some mappings require multiple events to preserve AG-UI lifecycle semantics.

I'd study AG-UI before freezing our internal event types.

## 9. Cross-device security

I would retain Tanit's existing authenticated pairing as the trust foundation.

A2A should integrate with:

- Existing device identities and pinned keys.
- Authenticated transport.
- Account and tenant isolation.
- Per-device capability grants.
- Per-task authorization.
- Artifact access permissions.
- Existing consent workflow.

An A2A agent advertising `desktop.automation` does not automatically grant another device permission to use it.

For artifacts, avoid transmitting host-local absolute paths.

```json
{
  "artifactId": "art-8392",
  "name": "workshop-summary.mp4",
  "parts": [
    {
      "url": "https://desktop.example/artifacts/art-8392",
      "mediaType": "video/mp4"
    }
  ]
}
```

Use authorized resource URLs for interoperable clients and Tanit VFS references where both parties support them.

## 10. Suggested source structure

```text
packages/commons.cpp/src/events/
    event_context.hpp
    event_dispatcher.hpp
    event_sink.hpp

packages/llm.cpp/src/llm/agent/
    agent_events.hpp
    agent_task.hpp
    agent_task_store.hpp
    agent_emitter.hpp

packages/node.cpp/src/protocols/
    a2a/
        agent_card.cpp
        task_routes.cpp
        task_stream.cpp
        artifact_adapter.cpp
        client.cpp

    agui/
        event_adapter.cpp
        stream_routes.cpp

    openai/
        chat_completions.cpp
        responses.cpp

    mcp/
        server.cpp
        client.cpp
```

## 11. What I would implement first

| Priority | Feature |
|---|---|
| P0 | Common typed event dispatcher |
| P0 | Task lifecycle compatible with A2A |
| P0 | Execution identity and tenant isolation |
| P0 | SQLite task and event persistence |
| P1 | AG-UI-compatible streaming adapter |
| P1 | A2A Agent Card |
| P1 | A2A submit, get, list, cancel and subscribe |
| P2 | A2A client for remote delegation |
| P2 | Capability-based device selection |
| P3 | Third-party agent interoperability |
| P3 | Push notifications and additional bindings |

**My recommendation for Tanit is to adopt A2A for delegation, AG-UI for presentation, MCP for tool interoperability and retain your own typed event system underneath.**

The particularly interesting opportunity is that every Tanit installation could become both an A2A client and an A2A server. Your phone, desktop and server could cooperate as independent agents while retaining local execution, local data and individual permissions.