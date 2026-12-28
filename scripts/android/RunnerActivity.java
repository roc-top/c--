package org.cminus.runner;

import android.app.Activity;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

public final class RunnerActivity extends Activity {
    private Process process;
    private TextView outputView;
    private EditText inputView;
    private ScrollView scrollView;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);

        outputView = new TextView(this);
        outputView.setTypeface(Typeface.MONOSPACE);
        outputView.setTextSize(14);
        outputView.setTextIsSelectable(true);
        scrollView = new ScrollView(this);
        scrollView.addView(outputView, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(scrollView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1.0f));

        LinearLayout inputRow = new LinearLayout(this);
        inputRow.setOrientation(LinearLayout.HORIZONTAL);
        inputView = new EditText(this);
        inputView.setHint("stdin");
        inputView.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
        inputRow.addView(inputView, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));
        Button send = new Button(this);
        send.setText("Send");
        inputRow.addView(send);
        root.addView(inputRow);

        setContentView(root);
        send.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View view) {
                sendInput();
            }
        });

        startProgram();
        startReader();
    }

    private void startProgram() {
        File program = new File(getApplicationInfo().nativeLibraryDir, "libcminus_program.so");
        if (!program.isFile()) {
            outputView.setText("missing packaged program: " + program.getAbsolutePath());
            return;
        }
        try {
            ProcessBuilder builder = new ProcessBuilder(program.getAbsolutePath());
            builder.redirectErrorStream(true);
            builder.directory(getFilesDir());
            // The program's stdout is a pipe in this runner. Ask the C runtime
            // for line-buffered stdout so interactive prompts/newlines appear
            // while the program is still running.
            builder.environment().put("CMINUS_STDIO_LINE_BUFFERED", "1");
            process = builder.start();
        } catch (IOException error) {
            outputView.setText("cannot start program: " + error);
        }
    }

    private void startReader() {
        if (process == null) return;
        final Process running = process;
        Thread reader = new Thread(new Runnable() {
            @Override
            public void run() {
                final InputStream input = running.getInputStream();
                byte[] buffer = new byte[4096];
                String suffix = "\n[exited with code ";
                try {
                    int count;
                    while ((count = input.read(buffer)) >= 0) {
                        if (count == 0) continue;
                        final String text = new String(buffer, 0, count, StandardCharsets.UTF_8);
                        mainHandler.post(new Runnable() {
                            @Override
                            public void run() {
                                appendOutput(text);
                            }
                        });
                    }
                    suffix += running.waitFor() + "]\n";
                } catch (IOException error) {
                    suffix += "unknown: " + error + "]\n";
                } catch (InterruptedException error) {
                    Thread.currentThread().interrupt();
                    return;
                }
                final String tail = suffix;
                mainHandler.post(new Runnable() {
                    @Override
                    public void run() {
                        appendOutput(tail);
                    }
                });
            }
        });
        reader.setDaemon(true);
        reader.start();
    }

    private void appendOutput(String text) {
        outputView.append(text);
        scrollView.post(new Runnable() {
            @Override
            public void run() {
                scrollView.fullScroll(View.FOCUS_DOWN);
            }
        });
    }

    private void sendInput() {
        if (process == null) return;
        final String text = inputView.getText().toString() + "\n";
        try {
            OutputStream output = process.getOutputStream();
            output.write(text.getBytes(StandardCharsets.UTF_8));
            output.flush();
        } catch (IOException error) {
            appendOutput("\n[cannot write stdin: " + error + "]\n");
        }
        inputView.setText("");
    }

    @Override
    protected void onDestroy() {
        if (process != null) process.destroy();
        super.onDestroy();
    }
}
