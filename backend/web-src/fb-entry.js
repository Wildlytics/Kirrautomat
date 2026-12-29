// Nur die benötigten Teile des Firebase-SDK, gebündelt zu web/fb.js
export { initializeApp } from "firebase/app";
export { getAuth, GoogleAuthProvider, signInWithPopup, signInWithRedirect, onAuthStateChanged, signOut } from "firebase/auth";
export {
  getFirestore, collection, doc, query, where, orderBy, limit, onSnapshot, updateDoc, addDoc, deleteDoc, serverTimestamp,
} from "firebase/firestore";
export { getFunctions, httpsCallable } from "firebase/functions";
