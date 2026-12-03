package me.phie.tawc.mcp

import android.content.Context
import android.util.Log
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.security.MessageDigest
import java.util.concurrent.Executors
import kotlin.concurrent.thread
import org.json.JSONArray
import org.json.JSONObject

/**
 * Process-wide owner of the one [McpServer] instance.
 *
 * Started from [me.phie.tawc.TawcApplication] when the user has enabled
 * the server, and from the MCP screen when they toggle it. Lives in the
 * app process rather than a separate service: the tools call in-process
 * singletons (OperationsRegistry, InstallationStore, the compositor
 * bridge), and TAWC already keeps its process alive with a foreground
 * session while anything is running in a rootfs.
 */
object McpRuntime {
    private const val TAG = "tawc-mcp"

    @Volatile private var server: McpServer? = null

    @Synchronized
    fun ensureStarted(context: Context) {
        if (!McpSettings.enabled) return
        if (server != null) return
        val instance = McpServer(
            context.applicationContext,
            McpSettings.port,
            McpSettings.token(context),
            McpSettings.allowLan,
        )
        try {
            instance.start()
            server = instance
            Log.i(TAG, "MCP server listening on ${instance.boundAddress}")
        } catch (t: Throwable) {
            Log.e(TAG, "MCP server failed to start on port ${McpSettings.port}", t)
            runCatching { instance.stop() }
        }
    }

    @Synchronized
    fun stop() {
        server?.stop()
        server = null
    }

    @Synchronized
    fun restart(context: Context) {
        stop()
        ensureStarted(context)
    }

    fun isRunning(): Boolean = server?.isRunning == true

    fun address(): String? = server?.boundAddress
}

/**
 * Minimal MCP server: JSON-RPC 2.0 over HTTP (the "streamable HTTP"
 * transport, single JSON response per POST — no SSE stream, which the
 * protocol allows and every current client accepts).
 *
 * Deliberately dependency-free: the app already ships org.json and a
 * JVM, and adding Ktor/Netty for one loopback endpoint would dwarf the
 * feature. The HTTP subset implemented here is exactly what an MCP
 * client sends: POST /mcp with a JSON body, a bearer token header, and
 * an occasional OPTIONS preflight.
 *
 * Security: binds 127.0.0.1 unless the user opts into LAN access, and
 * every request must carry `Authorization: Bearer <token>` (or
 * `X-Tawc-Token`), compared in constant time. There is no unauthenticated
 * endpoint that returns data.
 */
class McpServer(
    private val context: Context,
    private val port: Int,
    private val token: String,
    private val allowLan: Boolean,
) {
    private val tools = McpTools(context)
    private val socket = ServerSocket()
    private val clients = Executors.newCachedThreadPool()
    @Volatile private var running = false
    @Volatile private var acceptThread: Thread? = null
    private val startedAt = System.currentTimeMillis()

    val isRunning: Boolean get() = running
    var boundAddress: String = ""

    fun start() {
        val address = InetAddress.getByName(if (allowLan) "0.0.0.0" else "127.0.0.1")
        socket.reuseAddress = true
        socket.bind(InetSocketAddress(address, port), 64)
        boundAddress = "${address.hostAddress}:$port"
        running = true
        acceptThread = thread(name = "tawc-mcp-accept", isDaemon = true) {
            while (running) {
                val client = try {
                    socket.accept()
                } catch (_: IOException) {
                    break
                }
                clients.execute { runCatching { handle(client) } }
            }
        }
    }

    fun stop() {
        running = false
        runCatching { socket.close() }
        clients.shutdownNow()
        acceptThread?.interrupt()
        acceptThread = null
    }

    // ------------------------------------------------------------- HTTP

    private fun handle(client: Socket) {
        client.use { s ->
            s.soTimeout = 30_000
            val input = BufferedInputStream(s.getInputStream())
            val output = BufferedOutputStream(s.getOutputStream())
            val requestLine = readLine(input) ?: return
            val parts = requestLine.split(' ')
            if (parts.size < 2) {
                respond(output, 400, "text/plain", "bad request")
                return
            }
            val method = parts[0].uppercase()
            val target = parts[1].substringBefore('?')
            val headers = HashMap<String, String>()
            while (true) {
                val line = readLine(input) ?: break
                if (line.isEmpty()) break
                val colon = line.indexOf(':')
                if (colon > 0) {
                    headers[line.substring(0, colon).trim().lowercase()] =
                        line.substring(colon + 1).trim()
                }
            }
            val length = headers["content-length"]?.toIntOrNull() ?: 0
            if (length < 0 || length > MAX_BODY_BYTES) {
                respond(output, 413, "text/plain", "request too large")
                return
            }
            val body = ByteArray(length)
            if (length > 0) readFully(input, body)

            if (method == "OPTIONS") {
                respond(output, 204, "text/plain", "")
                return
            }
            if (target == "/health") {
                val text = JSONObject()
                    .put("ok", true)
                    .put("app", "tawc-mcp")
                    .put("uptime_ms", System.currentTimeMillis() - startedAt)
                    .toString()
                respond(output, 200, "application/json", text)
                return
            }
            if (target == "/") {
                respond(
                    output, 200, "text/plain",
                    "TAWC MCP server. POST JSON-RPC to /mcp with Authorization: Bearer <token>.\n",
                )
                return
            }
            if (!authorized(headers)) {
                respond(output, 401, "application/json", "{\"error\":\"unauthorized\"}")
                return
            }
            if (method == "POST" && (target == "/mcp" || target == "/")) {
                val response = handleRpc(body)
                if (response == null) {
                    respond(output, 202, "text/plain", "")
                } else {
                    respond(output, 200, "application/json", response)
                }
                return
            }
            if (method == "GET" && target == "/mcp") {
                // No server-initiated stream: tell the client so instead
                // of holding the connection open forever.
                respond(output, 405, "text/plain", "SSE stream not supported; POST JSON-RPC instead")
                return
            }
            respond(output, 404, "text/plain", "not found")
        }
    }

    private fun authorized(headers: Map<String, String>): Boolean {
        val header = headers["authorization"] ?: headers["x-tawc-token"] ?: return false
        val presented = header.removePrefix("Bearer ").removePrefix("bearer ").trim()
        val a = presented.toByteArray(Charsets.UTF_8)
        val b = token.toByteArray(Charsets.UTF_8)
        return MessageDigest.isEqual(a, b)
    }

    private fun readLine(input: InputStream): String? {
        val buf = ByteArrayOutputStream()
        while (true) {
            val b = input.read()
            if (b < 0) return if (buf.size() == 0) null else buf.toString("UTF-8")
            if (b == '\n'.code) {
                val s = buf.toString("UTF-8")
                return s.removeSuffix("\r")
            }
            buf.write(b)
            if (buf.size() > MAX_HEADER_LINE) return null
        }
    }

    private fun readFully(input: InputStream, target: ByteArray) {
        var off = 0
        while (off < target.size) {
            val n = input.read(target, off, target.size - off)
            if (n < 0) break
            off += n
        }
    }

    private fun respond(output: BufferedOutputStream, status: Int, contentType: String, text: String) {
        val body = text.toByteArray(Charsets.UTF_8)
        val reason = when (status) {
            200 -> "OK"
            202 -> "Accepted"
            204 -> "No Content"
            400 -> "Bad Request"
            401 -> "Unauthorized"
            404 -> "Not Found"
            405 -> "Method Not Allowed"
            413 -> "Payload Too Large"
            else -> "Error"
        }
        val head = buildString {
            append("HTTP/1.1 $status $reason\r\n")
            append("Content-Type: $contentType; charset=utf-8\r\n")
            append("Content-Length: ${body.size}\r\n")
            append("Access-Control-Allow-Origin: *\r\n")
            append("Access-Control-Allow-Headers: Authorization, Content-Type, Mcp-Session-Id, Mcp-Protocol-Version, X-Tawc-Token\r\n")
            append("Access-Control-Allow-Methods: POST, GET, OPTIONS\r\n")
            append("Connection: close\r\n")
            append("\r\n")
        }.toByteArray(Charsets.UTF_8)
        output.write(head)
        if (body.isNotEmpty()) output.write(body)
        output.flush()
    }

    // --------------------------------------------------------- JSON-RPC

    private fun handleRpc(body: ByteArray): String? {
        val request = try {
            JSONObject(String(body, Charsets.UTF_8))
        } catch (_: Throwable) {
            return errorResponse(JSONObject.NULL, -32700, "parse error")
        }
        val method = request.optString("method", "")
        if (!request.has("id") || method.startsWith("notifications/")) {
            // Notification (most commonly notifications/initialized):
            // no response body, HTTP 202.
            return null
        }
        val id = request.opt("id")
        return when (method) {
            "initialize" -> resultResponse(id, initializeResult(request))
            "ping" -> resultResponse(id, JSONObject())
            "tools/list" -> resultResponse(id, JSONObject().put("tools", tools.listJson()))
            "tools/call" -> callTool(id, request.optJSONObject("params") ?: JSONObject())
            "resources/list" -> resultResponse(id, JSONObject().put("resources", JSONArray()))
            "prompts/list" -> resultResponse(id, JSONObject().put("prompts", JSONArray()))
            "logging/setLevel" -> resultResponse(id, JSONObject())
            else -> errorResponse(id, -32601, "method not found: $method")
        }
    }

    private fun initializeResult(request: JSONObject): JSONObject {
        val requested = request.optJSONObject("params")?.optString("protocolVersion")
        val version = when (requested) {
            "2024-11-05", "2025-03-26", "2025-06-18" -> requested
            else -> "2025-06-18"
        }
        return JSONObject()
            .put("protocolVersion", version)
            .put(
                "capabilities",
                JSONObject().put("tools", JSONObject().put("listChanged", false)),
            )
            .put(
                "serverInfo",
                JSONObject()
                    .put("name", "tawc-mcp")
                    .put("title", "TAWC MCP")
                    .put("version", "1.0.0"),
            )
            .put(
                "instructions",
                "Controls a TAWC (Tess's Android Wayland Compositor) install: create and " +
                    "maintain rootless Linux environments on this Android device. Typical loop: " +
                    "tawc_status -> tawc_list_distros -> tawc_probe_url (check the mirror) -> " +
                    "tawc_install -> tawc_exec (run packages/programs) -> tawc_get_installation. " +
                    "If a bootstrap URL is dead, find a working mirror and pass bootstrap_url " +
                    "plus signature_url or sha256 to tawc_install; the override persists. " +
                    "Before a risky change call tawc_backup, and put it back with tawc_restore; " +
                    "tawc_export/tawc_import move a distro to and from a user-visible archive. " +
                    "Long operations return an op_id: poll tawc_operation or use wait=true. " +
                    "When a failure is about a URL the app cannot reach or a guest file that " +
                    "must be corrected first, repair it at runtime instead of waiting for a " +
                    "build: tawc_hotfix_test the URL/command, then tawc_hotfix_set a " +
                    "url_rewrite / url_static / exec_pre / exec_post rule and retry — rules " +
                    "live outside the APK and are hot-reloaded. tawc_fetch downloads an " +
                    "artefact into app storage when no rewrite can make the URL reachable.",
            )
    }

    private fun callTool(id: Any?, params: JSONObject): String {
        val name = params.optString("name", "")
        val args = params.optJSONObject("arguments") ?: JSONObject()
        val result = try {
            val out = tools.call(name, args)
            JSONObject()
                .put("content", JSONArray().put(JSONObject().put("type", "text").put("text", out.toString())))
                .put("isError", false)
        } catch (e: ToolException) {
            toolError(e.message ?: "tool failed")
        } catch (t: Throwable) {
            Log.w("tawc-mcp", "tool $name failed", t)
            toolError("${t.javaClass.simpleName}: ${t.message ?: "unknown error"}")
        }
        return resultResponse(id, result)
    }

    private fun toolError(message: String): JSONObject = JSONObject()
        .put("content", JSONArray().put(JSONObject().put("type", "text").put("text", message)))
        .put("isError", true)

    private fun resultResponse(id: Any?, result: JSONObject): String = JSONObject()
        .put("jsonrpc", "2.0")
        .put("id", id)
        .put("result", result)
        .toString()

    private fun errorResponse(id: Any?, code: Int, message: String): String = JSONObject()
        .put("jsonrpc", "2.0")
        .put("id", id ?: JSONObject.NULL)
        .put("error", JSONObject().put("code", code).put("message", message))
        .toString()

    companion object {
        private const val MAX_BODY_BYTES = 8 * 1024 * 1024
        private const val MAX_HEADER_LINE = 16 * 1024
    }
}
