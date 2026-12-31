Leak-free TcpConnection, TcpClient and TcpServer examples
=========================================================

This page contains three end-to-end examples — a custom :cpp:class:`TcpConnection`
protocol, a :cpp:class:`TcpClient` request/response, and a :cpp:class:`TcpServer`
echo service — written so that they do not leak memory or TCP control blocks
on any well-behaved or error path.

The lwIP side of the lifecycle is already covered in :doc:`lwip-raw-api`; this
page focuses on the invariants of the Sming wrappers that surround it.

Lifecycle rules you must respect
--------------------------------

Every example below assumes the following rules. If you break any of them, the
example will leak.

1. **Heap allocation only.** :cpp:class:`TcpConnection`, :cpp:class:`TcpClient`
   and :cpp:class:`TcpServer` must be created with ``new``. They participate
   in a self-destruct protocol that ends with ``delete this``; a stack object
   will crash the second time the destructor runs.

2. **Do not ``delete`` an ``autoSelfDestruct`` client.**
   :cpp:class:`TcpClient` defaults to ``autoSelfDestruct = true``: it deletes
   itself after the connection closes and the completion delegate has run.
   Calling ``delete client`` by hand races with the self-destruct and
   double-frees.

3. **``TcpClient::send(IDataSourceStream*)`` takes ownership of the stream.**
   The client will delete it when it is finished with it. Never ``delete`` the
   stream yourself, never keep a dangling pointer to it, and never pass a
   stack-allocated stream.

4. **Delegates must not capture a raw pointer to a self-destructing object.**
   A lambda like ``[this]{ ... }`` set on an ``autoSelfDestruct`` client is
   dangling the moment the client self-deletes. Prefer member-function
   delegates (``Delegate<...>(&Klass::method, this)``) on long-lived objects.

5. **``TcpServer::shutdown()`` deletes the server when the last connection
   closes.** Do not touch the server pointer after you call ``shutdown()``.

6. **Set SSL options before** ``connect()``. ``setSslInitHandler()`` must be
   wired up before the initial ``connect()`` call so the handler fires during
   the handshake.

Example 1 — Custom TcpConnection (a tiny "whois"-style client)
--------------------------------------------------------------

Use :cpp:class:`TcpConnection` directly when you need total control over the
callback behaviour. The connection sends a single line and prints whatever
comes back until the peer closes.

.. code-block:: cpp

    #include <SmingCore.h>

    class WhoisQuery : public TcpConnection
    {
    public:
        // autoDestruct=true: the framework deletes us after onClosed() runs.
        WhoisQuery(String server, uint16_t port, String query)
            : TcpConnection(true), server(std::move(server)), port(port),
              query(std::move(query))
        {
            setTimeOut(30); // seconds
        }

        bool start()
        {
            // connect() returns false if the pcb or DNS could not be set up;
            // the pcb is freed internally in that case (no leak on failure).
            return connect(server, port);
        }

    protected:
        err_t onConnected(err_t err) override
        {
            if(err != ERR_OK) {
                return TcpConnection::onConnected(err);
            }
            // Append CRLF per the whois protocol.
            String line = query + "\r\n";
            write(line.c_str(), line.length(), TCP_WRITE_FLAG_COPY);
            flush();
            return TcpConnection::onConnected(err);
        }

        err_t onReceive(pbuf* buf) override
        {
            if(buf == nullptr) {
                // Peer closed. Base class handles the shutdown.
                return TcpConnection::onReceive(buf);
            }
            // Walk the pbuf chain; Sming passes the chain head as `buf`.
            for(auto* p = buf; p != nullptr; p = p->next) {
                Serial.write(static_cast<const char*>(p->payload), p->len);
            }
            // DO NOT pbuf_free(buf) -- TcpConnection::internalOnReceive owns it.
            return TcpConnection::onReceive(buf);
        }

        void onClosed() override
        {
            Serial << endl << _F("[whois closed]") << endl;
            // No `delete this` needed -- autoSelfDestruct does it for us
            // once internalOnReceive returns and callbackRefs reaches 0.
        }

    private:
        String server;
        uint16_t port;
        String query;
    };

    // Kick off a lookup. The object cleans itself up; `start()` returning false
    // means setup failed and the object has already released its pcb.
    void queryWhois()
    {
        auto conn = new WhoisQuery(F("whois.iana.org"), 43, F("example.com"));
        if(!conn->start()) {
            delete conn;    // start() failed BEFORE auto-destruct took over
        }
    }

Why this is leak-free:

- The connection is heap-allocated and never deleted by the user on the
  success path — ``autoSelfDestruct`` handles it after ``onClosed()``.
- On ``start()`` failure, no pcb was ever handed to the auto-destruct machinery,
  so the caller must ``delete`` the object. :cpp:func:`TcpConnection::connect`
  calls ``freePcb()`` internally on its own error paths, so there is no pcb
  to worry about.
- ``onReceive`` reads the payload and returns. ``internalOnReceive`` in the
  base class owns the pbuf and frees it; subclasses must never ``pbuf_free``.
- ``setTimeOut(30)`` makes sure a server that never responds does not keep
  the object alive forever.

Example 2 — TcpClient request/response with a stream body
---------------------------------------------------------

The more common pattern: :cpp:class:`TcpClient` with delegates. This example
POSTs a telemetry sample to a plain-TCP endpoint, collects the response, and
closes cleanly.

.. code-block:: cpp

    #include <SmingCore.h>
    #include <Data/Stream/MemoryDataStream.h>
    #include <memory>

    namespace {

    class TelemetryReporter
    {
    public:
        TelemetryReporter(String host, uint16_t port)
            : host(std::move(host)), port(port) {}

        void send(float temperature, float humidity)
        {
            if(client != nullptr) {
                // Already in flight. Drop this sample rather than queueing --
                // queueing is a feature your application may or may not want.
                return;
            }

            // Delegates use member-function form so the Reporter object owns
            // the "this" binding. The TcpClient is autoSelfDestruct; the
            // Reporter outlives it.
            client = new TcpClient(
                TcpClientCompleteDelegate(&TelemetryReporter::onComplete, this),
                TcpClientDataDelegate(&TelemetryReporter::onReceive, this));
            client->setTimeOut(20);

            auto body = std::make_unique<MemoryDataStream>();
            body->print(_F("T="));
            body->print(temperature, 2);
            body->print(_F(" H="));
            body->print(humidity, 2);
            body->print('\n');

            // After connect(), the client owns its pcb. Streams passed to
            // send() become owned by the client too -- release the unique_ptr
            // only after send() has accepted it.
            if(!client->connect(host, port)) {
                delete client;              // connect() failed, pcb freed inside
                client = nullptr;
                return;
            }
            const bool closeAfterSent = true;
            if(!client->send(body.get(), closeAfterSent)) {
                // The client declined the stream; we still own it.
                // The client itself will be reaped via its own close path.
                client->close();
                return;
            }
            body.release();                 // ownership transferred to client
        }

    private:
        bool onReceive(TcpClient&, char* data, int size)
        {
            response.concat(data, size);
            return true;   // keep receiving
        }

        void onComplete(TcpClient&, bool success)
        {
            // The client is about to self-destruct -- do not keep a reference.
            Serial << _F("Telemetry ") << (success ? _F("OK") : _F("FAIL"))
                   << _F(": ") << response << endl;
            response = nullptr;
            client = nullptr;
        }

        String host;
        uint16_t port;
        String response;
        TcpClient* client = nullptr;
    };

    TelemetryReporter reporter(F("telemetry.example.com"), 9000);
    SimpleTimer timer;

    } // namespace

    void startReporting()
    {
        timer.initializeMs<60 * 1000>([]() {
            reporter.send(readTemperature(), readHumidity());
        }).start();
    }

Why this is leak-free:

- :cpp:class:`TcpClient` is created with ``new`` (never on the stack) and is
  never ``delete``\ d on the success path — ``autoSelfDestruct`` handles it.
- Stream ownership is unambiguous: a ``std::unique_ptr`` guards the body
  until :cpp:func:`TcpClient::send` accepts it; only then is ``release()``
  called. If ``send()`` returns ``false`` the ``unique_ptr`` still owns the
  stream and frees it at scope exit.
- If ``connect()`` fails synchronously we ``delete`` the client; its
  destructor runs :cpp:func:`TcpConnection::close` which releases the pcb
  through the fixed error paths.
- Delegates are member functions bound to ``TelemetryReporter``, whose
  lifetime is static here (``namespace`` global). A lambda capturing ``this``
  of the client would have been dangling once ``autoSelfDestruct`` fired.
- ``closeAfterSent = true`` makes the completion delegate run once the whole
  body has been ACK'd. The reporter clears its ``client`` pointer there —
  after that point the ``TcpClient`` deletes itself.
- Only one request is in flight at a time, so we never leak by overwriting a
  live ``client`` pointer.

Example 3 — TcpServer echo service with per-connection state
------------------------------------------------------------

The server owns a list of active clients and tears them down cleanly on
shutdown. ``TcpServer`` deletes itself when the last connection has closed
*after* ``shutdown()`` is called, so your application must drop its pointer
to the server at that moment.

.. code-block:: cpp

    #include <SmingCore.h>

    class EchoServer : public TcpServer
    {
    public:
        EchoServer()
            : TcpServer(TcpClientDataDelegate(&EchoServer::onData, this),
                        TcpClientCompleteDelegate(&EchoServer::onClientDone, this))
        {
            maxConnections = 8;     // refuse further connects past this
            setKeepAlive(60);       // seconds; keep-alive is wired in the base
        }

    private:
        bool onData(TcpClient& client, char* data, int size)
        {
            // Echo + line counter per connection. Per-connection state goes
            // into the TcpClient via its destroyed-delegate (or a map).
            auto& counter = countersFor(&client);
            for(int i = 0; i < size; ++i) {
                if(data[i] == '\n') ++counter;
            }
            // sendString returns false if the send queue is full; the client
            // will trigger onReadyToSendData later. For an echo server a
            // dropped line is acceptable -- a real app would buffer.
            client.sendString(String(data, size));
            return true;
        }

        void onClientDone(TcpClient& client, bool)
        {
            // Called as the client self-destructs. Clean up our side map
            // entry here; do NOT touch `client` after this returns.
            counters.remove(&client);
        }

        unsigned& countersFor(TcpClient* client)
        {
            if(!counters.contains(client)) {
                counters[client] = 0;
            }
            return counters[client];
        }

        HashMap<TcpClient*, unsigned> counters;
    };

    namespace {
    EchoServer* server = nullptr;
    }

    void startEcho()
    {
        if(server != nullptr) return;
        server = new EchoServer;
        if(!server->listen(23)) {
            delete server;                  // listen() released the pcb already
            server = nullptr;
        }
    }

    void stopEcho()
    {
        if(server == nullptr) return;
        server->shutdown();                 // may `delete this` synchronously
        server = nullptr;                   // never use the pointer again
    }

Why this is leak-free:

- The server is heap-allocated once and only ``new``\ d/``delete``\ d
  symmetrically. If ``listen()`` fails there are no clients to orphan, so a
  direct ``delete`` is safe.
- Per-connection state lives in a ``HashMap`` keyed by ``TcpClient*``. The
  ``onClientDone`` delegate runs as the client self-destructs — the last
  opportunity to drop the map entry. After it returns the key is invalid; a
  late insert would leak.
- :cpp:func:`TcpServer::shutdown` closes the listen pcb, marks the server as
  shutting down, and (if ``connections`` is empty) ``delete this``\ es
  immediately. If there are still live connections it lowers their timeouts
  to 1 second so they close promptly, then ``delete this``\ es when the last
  :cpp:func:`TcpServer::onClientDestroy` fires. Either way, the application
  must drop its pointer at the ``shutdown()`` site.
- ``maxConnections`` is honoured in :cpp:func:`TcpServer::onAccept`: beyond
  the cap, the accept returns ``ERR_ABRT`` and lwIP aborts the new pcb —
  no new ``TcpClient`` is constructed, no leak.
- The receive delegate returns ``true`` on backpressure (``sendString``
  returning ``false``) rather than ``false``, which would ``ERR_ABRT`` the
  pcb and leave data unprocessed.

Common pitfalls
---------------

The failures below were found repeatedly during this component's security
review and in the Sming bug tracker. They are not hypothetical.

1. **Stack-allocating a TcpClient/Server.** The self-destruct protocol calls
   ``delete this``. A stack object will crash at the second destructor.

2. **Reusing a TcpClient after it self-destructs.** If you keep a pointer
   past ``onComplete``, the next dereference is a UAF. Null out the pointer
   in the completion delegate (Example 2) or use ``setDestroyedDelegate`` to
   be notified.

3. **Passing a stack stream to ``TcpClient::send``.** The client will
   ``delete`` it when done. The crash comes much later — usually on the
   next TCP tick — and is hard to pin to the original call.

4. **Lambdas that capture ``this`` from a self-destructing client.**
   ``client->setCompleteDelegate([this]{ cleanup(); })`` where ``this``
   refers to the client: dangling by the time ``cleanup()`` runs. Capture
   a stable owner instead (as in Example 2), or use member-function
   delegates on the owner.

5. **Deleting the server while connections are live.**
   ``delete server`` runs the destructor synchronously; each live connection
   has a ``destroyedDelegate`` pointing back at the (now-freed) server. Use
   :cpp:func:`TcpServer::shutdown` instead — it detaches the delegates and
   defers ``delete this`` until connections drain.

6. **Returning ``false`` from the receive delegate as a "backpressure"
   signal.** ``false`` tells :cpp:class:`TcpClient` to abort the connection
   with ``ERR_ABRT``. For true backpressure, use the
   :cpp:class:`TcpConnection` ``ERR_MEM``-return path documented in
   :doc:`lwip-raw-api`, or buffer at the application layer.

7. **Calling ``connect()`` twice on a TcpConnection with an in-flight DNS
   lookup.** The second call is rejected (returns ``false``) since the fix
   in :source:`Sming/Components/Network/src/Network/TcpConnection.cpp`;
   check the return value and back off if it is ``false``.

See also
--------

- :doc:`lwip-raw-api` — the lwIP-side ownership rules that these wrappers
  rely on.
- :cpp:class:`TcpConnection`, :cpp:class:`TcpClient`, :cpp:class:`TcpServer`
  — reference API.
- :sample:`TcpClient_NarodMon` — minimal real-world ``TcpClient`` user.
- :sample:`TelnetServer` — realistic ``TcpServer`` with a line-based
  command processor.
- ``tests/HostTests/modules/Network/Arch/Host/TcpClient.cpp`` and
  ``TcpServer.cpp`` — regression tests for the lifetime contract described
  here.
