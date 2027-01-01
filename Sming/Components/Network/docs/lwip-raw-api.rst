LWIP Raw API with C++ classes
=============================

This guide shows how to wrap the lwIP `Raw/TCP API <https://lwip.fandom.com/wiki/Raw/TCP>`__
in C++ classes the way Sming's :cpp:class:`TcpConnection` and :cpp:class:`TcpServer` do,
and explains the pitfalls that make such wrappers prone to memory leaks and
use-after-free bugs.

Background
----------

The lwIP Raw API delivers events through C function pointers (``tcp_recv``,
``tcp_sent``, ``tcp_err``, ``tcp_poll``, ``tcp_accept``) attached to a
``tcp_pcb`` (protocol control block). It is **single-threaded** and
**callback-driven** — every event fires on the lwIP thread and the application
must return promptly without blocking.

Wrapping the Raw API in a C++ class gives you:

- A natural place to keep per-connection state (buffers, parser context, ...).
- Virtual ``on*`` methods subclasses can override instead of bare C callbacks.
- RAII cleanup of the ``tcp_pcb`` in the destructor.

The price is that **two independent lifetimes must be kept in sync**: the
``tcp_pcb`` owned by lwIP, and the C++ object attached to it via
``tcp_arg(pcb, this)``. Getting that bridge wrong causes leaks (pcb outlives
the object) or crashes (object outlives the pcb, or lwIP callback dereferences
a freed ``this``).

Basic example: an echo server
-----------------------------

The pattern used throughout Sming is:

1. Allocate the pcb in the constructor (or let the listener create one on accept).
2. Register static trampoline callbacks that recover ``this`` from
   ``tcp_arg`` and forward to virtual methods.
3. Detach callbacks and close the pcb in a ``close()`` method, called from the
   destructor.

The template below uses three ownership idioms so leaks become impossible by
construction rather than correct by vigilance:

- a ``std::unique_ptr<pbuf>`` with a custom deleter, so every exit path of the
  receive callback frees the pbuf exactly once;
- a private constructor plus a static ``adopt()`` factory, so the pcb is
  released by ``tcp_abort`` if the wrapper object cannot be allocated;
- a ``tcp_close`` → ``tcp_abort`` fallback in every teardown path, so a failed
  close never leaks the pcb.

.. code-block:: cpp

    #include <lwip/tcp.h>
    #include <memory>
    #include <new>

    namespace {
    // RAII pbuf ownership: the Raw API hands the pbuf to the recv callback
    // and does not take it back -- except when the callback returns ERR_MEM,
    // which asks lwIP to re-queue the pbuf for later retry. The example below
    // never returns ERR_MEM, so the guard always frees the pbuf; see the
    // "ERR_MEM" subsection in the advanced section for how to opt out.
    struct PbufDeleter {
        void operator()(pbuf* p) const noexcept { if(p) pbuf_free(p); }
    };
    using PbufPtr = std::unique_ptr<pbuf, PbufDeleter>;
    } // namespace

    class EchoConnection
    {
    public:
        // Factory: if the wrapper cannot be allocated, the pcb is aborted here
        // so the caller never has to reason about partially-adopted pcbs.
        static EchoConnection* adopt(tcp_pcb* pcb) noexcept
        {
            auto self = new (std::nothrow) EchoConnection(pcb);
            if(self == nullptr) {
                tcp_abort(pcb);
            }
            return self;
        }

        ~EchoConnection() { close(); }

        EchoConnection(const EchoConnection&) = delete;
        EchoConnection& operator=(const EchoConnection&) = delete;

    private:
        explicit EchoConnection(tcp_pcb* p) noexcept : pcb(p)
        {
            tcp_arg(pcb, this);
            tcp_recv(pcb, &sRecv);
            tcp_sent(pcb, &sSent);
            tcp_err(pcb,  &sErr);
            tcp_poll(pcb, &sPoll, 4);  // ~2s tick
        }

        void close() noexcept
        {
            if(pcb == nullptr) {
                return;
            }
            // Detach callbacks BEFORE closing so stragglers never see `this`.
            auto p = pcb;
            pcb = nullptr;
            tcp_arg(p, nullptr);
            tcp_recv(p, nullptr); tcp_sent(p, nullptr);
            tcp_err(p, nullptr);  tcp_poll(p, nullptr, 0);
            // tcp_close can return ERR_MEM; tcp_abort always frees the pcb.
            if(tcp_close(p) != ERR_OK) {
                tcp_abort(p);
            }
        }

        err_t onReceive(pbuf* p)
        {
            tcp_recved(pcb, p->tot_len);
            // Backpressure is a normal condition -- just drop if the send
            // window is full. A real server would buffer and resume on sSent.
            if(tcp_write(pcb, p->payload, p->len, TCP_WRITE_FLAG_COPY) == ERR_OK) {
                tcp_output(pcb);
            }
            return ERR_OK;
        }

        static err_t sRecv(void* arg, tcp_pcb* tpcb, pbuf* p, err_t err)
        {
            PbufPtr owned(p);   // frees p on every return path
            auto self = static_cast<EchoConnection*>(arg);

            if(self == nullptr) {
                // Orphaned pcb -- release it; fall back to abort on failure.
                if(tcp_close(tpcb) != ERR_OK) {
                    tcp_abort(tpcb);
                }
                return ERR_OK;
            }
            if(p == nullptr || err != ERR_OK) {
                // Peer closed or receive error: destructor tears down the pcb.
                delete self;
                return ERR_OK;
            }
            return self->onReceive(p);
        }

        static err_t sSent(void*, tcp_pcb*, u16_t) { return ERR_OK; }
        static err_t sPoll(void*, tcp_pcb*)        { return ERR_OK; }

        static void sErr(void* arg, err_t)
        {
            // lwIP has ALREADY freed the pcb here; pcb must never be touched.
            auto self = static_cast<EchoConnection*>(arg);
            if(self != nullptr) {
                self->pcb = nullptr;
                delete self;
            }
        }

        tcp_pcb* pcb;
    };

    class EchoServer
    {
    public:
        EchoServer() = default;
        ~EchoServer() { shutdown(); }

        EchoServer(const EchoServer&) = delete;
        EchoServer& operator=(const EchoServer&) = delete;

        bool listen(uint16_t port) noexcept
        {
            if(listener != nullptr) {
                return false;   // already listening -- refuse rather than leak
            }

            auto pcb = tcp_new();
            if(pcb == nullptr) {
                return false;
            }
            if(tcp_bind(pcb, IP_ADDR_ANY, port) != ERR_OK) {
                tcp_close(pcb);
                return false;
            }
            auto lp = tcp_listen(pcb);
            if(lp == nullptr) {
                // tcp_listen leaves the original pcb intact on failure.
                tcp_close(pcb);
                return false;
            }

            listener = lp;
            tcp_arg(listener, this);
            tcp_accept(listener, &sAccept);
            return true;
        }

        void shutdown() noexcept
        {
            if(listener == nullptr) {
                return;
            }
            auto p = listener;
            listener = nullptr;
            tcp_arg(p, nullptr);
            tcp_accept(p, nullptr);
            if(tcp_close(p) != ERR_OK) {
                tcp_abort(p);
            }
        }

    private:
        static err_t sAccept(void*, tcp_pcb* clientPcb, err_t err)
        {
            if(err != ERR_OK || clientPcb == nullptr) {
                return ERR_VAL;
            }
            // adopt() takes full ownership: it either stores the pcb in a
            // wrapper or releases it with tcp_abort. Either way we never
            // need to free clientPcb ourselves.
            return (EchoConnection::adopt(clientPcb) != nullptr) ? ERR_OK : ERR_MEM;
        }

        tcp_pcb* listener = nullptr;
    };

Why this is leak-free:

- ``PbufPtr`` makes it impossible to add a new ``return`` in ``sRecv`` that
  forgets ``pbuf_free``. Adding a branch cannot introduce a leak.
- ``adopt()`` is the only way to construct an ``EchoConnection``. If allocation
  fails, the pcb is released inside the factory; no caller has to remember to
  do it.
- ``EchoServer`` owns the listen pcb with RAII: its destructor calls
  ``shutdown()``, and copy is deleted so no double-free is possible.
- Every ``tcp_close()`` call has a ``tcp_abort()`` fallback. A pcb can fail
  to close cleanly but can never fail to be freed.
- ``tcp_err`` sets ``pcb = nullptr`` before ``delete self`` so the destructor
  sees the "already gone" state and skips teardown.
- All trampolines check ``arg == nullptr`` and release the orphaned pcb
  explicitly, so a connection object may be destroyed independently of its
  pcb without leaking either side.

Advanced: preventing leaks and use-after-free
---------------------------------------------

The basic template works for "happy path" traffic. Production code has to
survive the awkward combinations below. Each one is a bug fixed in Sming's
real :cpp:class:`TcpConnection` — treat this section as a checklist.

1. Reap the pcb on every synchronous error path in setup
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

A typical ``connect()`` sequence allocates a pcb, then does further work that
can fail:

.. code-block:: cpp

    bool connect(IpAddress addr, uint16_t port, bool useSsl)
    {
        if(pcb == nullptr) {
            pcb = tcp_new();
            if(pcb == nullptr) {            // 1. tcp_new can fail
                return false;
            }
            installCallbacks(pcb);
        }
        if(useSsl && !createSslSession()) { // 2. post-alloc failure
            freePcb();                      //    must release the pcb
            return false;
        }
        if(tcp_connect(pcb, addr, port, sConnected) != ERR_OK) {
            freePcb();                      // 3. tcp_connect failure
            return false;
        }
        return true;
    }

Every early return after ``tcp_new()`` **must** go through a single-source
cleanup helper. In Sming this is :cpp:func:`TcpConnection::freePcb`:

.. code-block:: cpp

    void freePcb()
    {
        if(pcb == nullptr) {
            return;
        }
        auto p = pcb;
        pcb = nullptr;
        tcp_arg(p, nullptr); tcp_sent(p, nullptr); tcp_recv(p, nullptr);
        tcp_err(p, nullptr); tcp_poll(p, nullptr, 0); tcp_accept(p, nullptr);
        if(tcp_close(p) != ERR_OK) {
            tcp_abort(p);
        }
    }

Rule of thumb: if an allocation can succeed in a function body, the function
must have exactly one cleanup path that frees it on every subsequent error.

When :cpp:func:`TcpConnection::connect` returns ``false`` during setup, the
unconnected pcb has already been released. No error callback or automatic
self-destruction is triggered: the caller still owns the connection object.
A rejected attempt to connect an already-active pcb leaves that connection intact.

If DNS resolution was asynchronous, ``connect()`` has already returned ``true``.
An immediate ``tcp_connect()`` failure after resolution releases the unconnected
pcb and delivers the lwIP error through ``onError()``. Automatic self-destruction
is deferred until the error handler returns, as for other asynchronous TCP errors.

2. Beware of lwIP functions that free the pcb on success *or* on failure
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

``tcp_listen()`` returns a *new* listen pcb and frees the original one on
success. On failure it returns ``nullptr`` and leaves the original intact.
Writing it as ``pcb = tcp_listen(pcb);`` silently leaks the pcb when
``tcp_listen`` fails:

.. code-block:: cpp

    auto listenPcb = tcp_listen(pcb);
    if(listenPcb == nullptr) {
        freePcb();                  // original pcb is still ours
        return false;
    }
    pcb = listenPcb;                // original pcb was freed by lwIP

Read the lwIP source for every call that has "may free" in its contract
(``tcp_listen``, ``tcp_listen_with_backlog``, ``tcp_close``).

3. ``tcp_recv`` owns the ``pbuf`` on every exit path (with one exception)
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

When the recv callback returns ``ERR_OK`` or ``ERR_ABRT``, lwIP will not
touch the pbuf again — the callback owns it. Returning either without calling
``pbuf_free(p)`` leaks the pbuf on every such packet. The easy bug is the
"escape" branch in a loop that processes decrypted data or chunked frames:

.. code-block:: cpp

    while(input.available() > 0) {
        int len = ssl->read(input, out);
        if(len < 0) {
            pbuf_free(p);           // easy to forget
            close();
            return ERR_ABRT;
        }
        ...
    }

Write the loop so the pbuf is freed exactly once, at a single exit label, no
matter which branch terminates it. The ``PbufPtr`` RAII guard in the basic
template above makes this an invariant of the code rather than a rule you
have to remember.

The exception to "the callback owns it" is ``ERR_MEM`` — covered next.

4. ``ERR_MEM``: handing the pbuf back to lwIP for retry
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

If the upper layer temporarily cannot accept a packet (its buffer is full, a
parser is mid-frame, flash is being written, …) the recv callback can return
``ERR_MEM``. lwIP responds by stashing the pbuf in ``pcb->refused_data`` and
redelivering it on the next tcp_input tick. The dispatch logic lives in
``lwip/src/core/tcp_in.c`` around line 512:

.. code-block:: c

    /* If the upper layer can't receive this data, store it */
    if (err != ERR_OK) {
        ...
        pcb->refused_data = recv_data;
        ...
    }

This is a legitimate backpressure mechanism, but it has three sharp edges:

- **Do not** call ``pbuf_free(p)`` on a pbuf you are about to return with
  ``ERR_MEM``. Freeing and returning ``ERR_MEM`` is a double-free the next
  time lwIP redelivers the "refused" pbuf.
- Do not call ``tcp_recved(pcb, p->tot_len)`` for a pbuf you are refusing.
  ``tcp_recved`` advances the TCP receive window; advertising credit for
  data you have not actually accepted lets the peer send more while you are
  already overflowed.
- ``pcb->refused_data`` holds **one** pbuf at a time. Returning ``ERR_MEM``
  on back-to-back packets does not queue them — subsequent packets are
  dropped until the refused one is drained.

With a RAII guard, opting out of the free is a single call — ``release()`` —
so you cannot accidentally do both:

.. code-block:: cpp

    static err_t sRecv(void* arg, tcp_pcb*, pbuf* p, err_t err)
    {
        PbufPtr owned(p);
        auto self = static_cast<MyConn*>(arg);
        if(self == nullptr || p == nullptr || err != ERR_OK) {
            // ...usual null/close/error handling; guard frees p...
            return ERR_OK;
        }

        if(!self->canAcceptNow()) {
            owned.release();         // ownership returns to lwIP
            return ERR_MEM;          // lwIP will redeliver on next tick
        }

        // Normal path: guard frees p on return.
        return self->onReceive(p);
    }

5. Pending async operations hold a dangling ``this``
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

``dns_gethostbyname`` is the classic example: it takes a callback and a
``void* arg``. If the connection object is destroyed before DNS resolves, the
callback fires with ``arg`` pointing at freed memory.

The fix is to introduce an indirection object that outlives the connection
and holds a *cancellable* back-pointer:

.. code-block:: cpp

    struct DnsLookup {
        MyConnection* owner;
        int port;
    };

    bool connect(const String& host, int port)
    {
        if(pending != nullptr) return false;      // one at a time
        pending = new DnsLookup{this, port};
        ip_addr_t addr;
        err_t r = dns_gethostbyname(host.c_str(), &addr,
                                    &MyConnection::sDns, pending);
        if(r == ERR_INPROGRESS) return true;
        delete pending; pending = nullptr;
        return r == ERR_OK ? internalConnect(addr, port) : (freePcb(), false);
    }

    ~MyConnection()
    {
        if(pending != nullptr) {
            pending->owner = nullptr;   // callback will see this and skip
            pending = nullptr;          // the DNS callback still frees the lookup
        }
        close();
    }

    static void sDns(const char*, const ip_addr_t* ip, void* arg)
    {
        auto look = static_cast<DnsLookup*>(arg);
        if(look->owner != nullptr) {
            look->owner->pending = nullptr;
            look->owner->onDns(ip, look->port);
        }
        delete look;                    // always free the lookup object
    }

The same pattern applies to anything else with a deferred callback: timers
you registered with lwIP, async filesystem reads, OTA progress.

6. Reentrancy: callbacks that close the connection
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

User code runs inside the lwIP callback. A user handler may legitimately
destroy the connection (``TcpClient::setCloseAfterSent`` does exactly this).
If the trampoline then tries to touch ``this`` on the way back up the stack
— for example to call ``checkSelfFree()`` — it is a use-after-free.

Sming solves this with a hand-rolled reference count — the zero-overhead
equivalent of wrapping the object in ``std::shared_ptr`` and having each
callback hold a local ``shared_ptr`` for its lifetime. It is incremented by
an RAII guard while the user handler runs:

.. code-block:: cpp

    class ScopedCallbackRef {
    public:
        explicit ScopedCallbackRef(Conn& c) : c(c) { ++c.callbackRefs; }
        ~ScopedCallbackRef() { --c.callbackRefs; }
    private:
        Conn& c;
    };

    err_t sRecv(void* arg, tcp_pcb*, pbuf* p, err_t)
    {
        auto self = static_cast<Conn*>(arg);
        err_t r;
        {
            ScopedCallbackRef scope(*self);
            r = self->onReceive(p);        // may call close() which sets pcb=nullptr
        }
        pbuf_free(p);
        self->checkSelfFree();             // safe: callbackRefs is back to 0
        return r;
    }

    void checkSelfFree()
    {
        if(pcb == nullptr && autoDestroy && callbackRefs == 0) {
            delete this;
        }
    }

Why not use ``std::shared_ptr`` directly? Two reasons: lwIP's ``tcp_arg`` is a
``void*``, so a ``shared_ptr`` cannot travel through it — you would have to
heap-allocate a ``shared_ptr<Conn>`` and give lwIP a pointer to that,
replacing the one-``uint8_t`` counter with an allocation plus manual
``delete`` of the heap-side strong ref; and the atomic control block of
``shared_ptr`` is overhead we do not need in lwIP's single-threaded
cooperative scheduler. The counter here protects exactly one invariant —
"do not delete while a callback is on the stack" — which is what we want and
nothing more.

Every entry point that invokes a user handler (recv, sent, poll, err,
connected, dns-response) must be wrapped the same way, or the
deferred-destroy contract has holes.

7. ``tcp_err`` has already freed the pcb
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The ``tcp_err`` callback is called *after* lwIP has freed the pcb. Any code
path that still thinks ``this->pcb`` is valid will dereference freed memory
the next time it tries to send or close. Set the member to ``nullptr`` as
the **first** thing you do in the error trampoline:

.. code-block:: cpp

    static void sErr(void* arg, err_t err)
    {
        auto self = static_cast<Conn*>(arg);
        if(self == nullptr) return;
        self->pcb = nullptr;                // before anything else
        {
            CallbackScope scope(*self);
            self->onError(err);
        }
        self->checkSelfFree();
    }

8. Close is not synchronous
~~~~~~~~~~~~~~~~~~~~~~~~~~~

``tcp_close()`` can return ``ERR_MEM`` when there is unsent data and lwIP
cannot allocate a FIN segment. If you just return at that point the pcb
leaks. Options:

- Fall back to ``tcp_abort()`` (sends RST, always frees the pcb).
- Or re-register a poll callback with ``nullptr`` ``arg`` that retries
  ``tcp_close`` on the next tick; this is Sming's
  :cpp:func:`TcpConnection::closeTcpConnection` strategy and has the
  advantage of flushing unsent data on a lightly-loaded system.

Either way, the close path must eventually free the pcb exactly once.

9. ``tcp_arg = nullptr`` doesn't unregister callbacks
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Clearing ``tcp_arg`` is a common "I'm done with this pcb" marker, but every
registered callback will still fire. Each trampoline must check for
``arg == nullptr`` and either close the pcb or at least avoid dereferencing
``this``. If you forget this check in one callback (for example
``tcp_sent``), lwIP will dereference ``static_cast<Conn*>(nullptr)``.

Checklist
---------

For every C++ wrapper around the lwIP Raw API, verify:

.. list-table::
   :widths: 5 95
   :header-rows: 0

   * - ✅
     - ``tcp_new`` return is null-checked.
   * - ✅
     - Every synchronous error path after ``tcp_new`` goes through a single
       ``freePcb()``-style helper.
   * - ✅
     - ``tcp_listen`` return is null-checked; original pcb is freed on failure.
   * - ✅
     - ``tcp_close`` failure falls back to ``tcp_abort``.
   * - ✅
     - Every exit path of ``tcp_recv`` that returns ``ERR_OK`` or ``ERR_ABRT``
       calls ``pbuf_free`` exactly once; paths that return ``ERR_MEM`` do not.
   * - ✅
     - ``tcp_err`` sets ``pcb = nullptr`` as its first action.
   * - ✅
     - Every async operation that holds a ``void* this`` is cancellable from
       the destructor.
   * - ✅
     - Every user-handler invocation is wrapped in a reentrancy guard; a
       deferred ``delete this`` check runs after the guard releases.
   * - ✅
     - All trampolines tolerate ``arg == nullptr`` (orphaned pcb).

See also
--------

- :cpp:class:`TcpConnection` — reference implementation of the pattern.
- :cpp:class:`TcpServer` — accept-side wrapper.
- `lwIP Raw/TCP API documentation <https://lwip.fandom.com/wiki/Raw/TCP>`__.
- `lwIP tcp.h <https://www.nongnu.org/lwip/2_1_x/tcp_8h.html>`__ for the
  authoritative contract of each callback.
