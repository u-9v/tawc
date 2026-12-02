package me.phie.tawc.mcp

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.graphics.Typeface
import android.os.Bundle
import android.text.InputType
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import me.phie.tawc.ui.buildChildScreen
import me.phie.tawc.ui.tawcCard
import me.phie.tawc.ui.tonalButton
import me.phie.tawc.ui.verticalLp

/**
 * The MCP control panel: enable/disable the server, choose the port,
 * read or rotate the bearer token, and see the exact client config.
 *
 * Kept deliberately plain (programmatic views, same helpers as
 * [me.phie.tawc.SettingsActivity]) because this screen is a diagnostic
 * surface, not a daily-use one.
 */
class McpActivity : AppCompatActivity() {

    private lateinit var statusView: TextView
    private lateinit var tokenView: TextView
    private lateinit var portField: EditText

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val scaffold = buildChildScreen("AI access (MCP)")
        val pad = (16 * resources.displayMetrics.density).toInt()
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad / 2, pad, pad)
        }

        column.addView(card(buildServerCard()), verticalLp(MATCH_PARENT, WRAP_CONTENT, bottomMargin = pad))
        column.addView(card(buildTokenCard()), verticalLp(MATCH_PARENT, WRAP_CONTENT, bottomMargin = pad))
        column.addView(card(buildClientCard()), verticalLp(MATCH_PARENT, WRAP_CONTENT, bottomMargin = pad))

        scaffold.content.addView(
            ScrollView(this).apply { addView(column) },
            LinearLayout.LayoutParams(MATCH_PARENT, MATCH_PARENT),
        )
        setContentView(scaffold.root)
    }

    override fun onResume() {
        super.onResume()
        refresh()
    }

    private fun card(body: android.view.View): android.view.View {
        val cardPad = (12 * resources.displayMetrics.density).toInt()
        val inner = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(cardPad, cardPad, cardPad, cardPad)
        }
        inner.addView(body)
        return tawcCard().apply { addView(inner) }
    }

    private fun buildServerCard(): android.view.View {
        val body = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }

        body.addView(title("Server"))
        statusView = TextView(this).apply {
            textSize = 13f
            setPadding(0, dp(4), 0, dp(8))
        }
        body.addView(statusView)

        val enable = CheckBox(this).apply {
            text = "Enable MCP server"
            isChecked = McpSettings.enabled
            setOnCheckedChangeListener { _, checked ->
                McpSettings.enabled = checked
                if (checked) {
                    McpSettings.token(this@McpActivity)
                    McpRuntime.restart(this@McpActivity)
                } else {
                    McpRuntime.stop()
                }
                refresh()
            }
        }
        body.addView(enable)

        body.addView(label("Port"))
        val portRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        portField = EditText(this).apply {
            inputType = InputType.TYPE_CLASS_NUMBER
            setText(McpSettings.port.toString())
            textSize = 14f
        }
        portRow.addView(portField, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
        portRow.addView(
            tonalButton("Apply") {
                val p = portField.text.toString().toIntOrNull()
                if (p == null || p !in 1024..65535) {
                    portField.error = "1024..65535"
                } else {
                    McpSettings.port = p
                    if (McpSettings.enabled) McpRuntime.restart(this) else McpRuntime.stop()
                    refresh()
                }
            },
            LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT).apply { marginStart = dp(8) },
        )
        body.addView(portRow)

        val lan = CheckBox(this).apply {
            text = "Allow LAN access (exposes the token-protected port on Wi-Fi)"
            isChecked = McpSettings.allowLan
            setOnCheckedChangeListener { _, checked ->
                McpSettings.allowLan = checked
                if (McpSettings.enabled) McpRuntime.restart(this@McpActivity)
                refresh()
            }
        }
        body.addView(lan)

        val restartRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(8), 0, 0)
        }
        restartRow.addView(tonalButton("Restart") {
            McpSettings.enabled = true
            McpRuntime.restart(this)
            refresh()
        })
        restartRow.addView(
            tonalButton("Stop") {
                McpSettings.enabled = false
                McpRuntime.stop()
                refresh()
            },
            LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT).apply { marginStart = dp(8) },
        )
        body.addView(restartRow)
        return body
    }

    private fun buildTokenCard(): android.view.View {
        val body = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        body.addView(title("Bearer token"))
        body.addView(label("Every request must send: Authorization: Bearer <token>"))
        tokenView = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            textSize = 12f
            setTextIsSelectable(true)
            setPadding(0, dp(6), 0, dp(6))
        }
        body.addView(tokenView)
        val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        row.addView(tonalButton("Copy") {
            val cm = getSystemService(ClipboardManager::class.java)
            cm.setPrimaryClip(ClipData.newPlainText("TAWC MCP token", tokenView.text))
            statusView.text = "Token copied to clipboard."
        })
        row.addView(
            tonalButton("Rotate") {
                McpSettings.rotateToken(this)
                if (McpSettings.enabled) McpRuntime.restart(this)
                refresh()
                statusView.text = "Token rotated; update your MCP client config."
            },
            LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT).apply { marginStart = dp(8) },
        )
        body.addView(row)
        return body
    }

    private fun buildClientCard(): android.view.View {
        val body = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        body.addView(title("Connect an MCP client"))
        body.addView(
            TextView(this).apply {
                textSize = 13f
                text = """
                    1. Keep TAWC running (any distro session or this screen).
                    2. From a PC with adb: adb forward tcp:${McpSettings.port} tcp:${McpSettings.port}
                    3. Point the client at http://127.0.0.1:${McpSettings.port}/mcp with the header above.

                    Example Claude Desktop / MCP client config:
                    {
                      "mcpServers": {
                        "tawc": {
                          "type": "http",
                          "url": "http://127.0.0.1:${McpSettings.port}/mcp",
                          "headers": { "Authorization": "Bearer <token>" }
                        }
                      }
                    }

                    The server speaks JSON-RPC 2.0 (MCP 2025-06-18) and exposes
                    34 tawc_* tools: install/uninstall, exec, files, mirrors,
                    package install, launcher apps, settings, URL probing,
                    backup/export/import/restore.
                """.trimIndent()
            },
            LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT),
        )
        body.addView(
            tonalButton("Copy config") {
                val json = """
                    {
                      "mcpServers": {
                        "tawc": {
                          "type": "http",
                          "url": "http://127.0.0.1:${McpSettings.port}/mcp",
                          "headers": { "Authorization": "Bearer ${McpSettings.token(this)}" }
                        }
                      }
                    }
                """.trimIndent()
                getSystemService(ClipboardManager::class.java)
                    .setPrimaryClip(ClipData.newPlainText("TAWC MCP config", json))
                statusView.text = "Client config copied (contains the token)."
            },
            LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT).apply { topMargin = dp(8) },
        )
        return body
    }

    private fun refresh() {
        tokenView.text = McpSettings.token(this)
        val running = McpRuntime.isRunning()
        val addr = McpRuntime.address() ?: "-"
        statusView.text = buildString {
            append(if (running) "RUNNING" else "STOPPED")
            append("  •  ")
            append(if (running) addr else "port ${McpSettings.port}")
            append(if (McpSettings.allowLan) " (LAN)" else " (loopback only)")
            append("\nEnabled: ${McpSettings.enabled}")
        }
        statusView.setTextColor(
            if (running) 0xFF2E7D32.toInt() else 0xFFB00020.toInt(),
        )
    }

    private fun title(text: String): TextView = TextView(this).apply {
        this.text = text
        textSize = 16f
        setTypeface(typeface, Typeface.BOLD)
        setPadding(0, 0, 0, dp(4))
    }

    private fun label(text: String): TextView = TextView(this).apply {
        this.text = text
        textSize = 12f
        setPadding(0, dp(6), 0, dp(2))
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()

    companion object {
        fun intent(context: android.content.Context): Intent =
            Intent(context, McpActivity::class.java)
    }
}
